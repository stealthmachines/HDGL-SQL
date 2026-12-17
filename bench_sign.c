/* bench_sign.c - one sign per statement, on one core.
 *
 *   speed      statements per second for one statement of 64 B, 256 B, 4 KiB, 1 MiB
 *   avalanche  one input bit flipped: share of the 256 output bits that change
 *   key        one key bit flipped: the same
 *   bias       each output bit over many messages: how far from one half
 *   store      statements per second with signs on and off
 *
 * Only the store's own sign code (zchg_sign_with / zchg_sign_statement). */
#define _POSIX_C_SOURCE 200809L
#include "zchg_store.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static void fill(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rnd(); }
static int pop256(const uint8_t *a, const uint8_t *b) { int c = 0; for (int i = 0; i < 32; i++) c += __builtin_popcount(a[i] ^ b[i]); return c; }

static zchg_sign_key_t *SK;
static double rate(int once, const uint8_t *m, size_t n) {          /* statements per second, best of 5 */
    const char *key = "bench-secret-32-bytes-long-key!!";
    uint8_t o[32]; double best = 0;
    long reps = (long)(2e7 / (n + 64)); if (reps < 3) reps = 3;
    for (int r = 0; r < 5; r++) {
        double t0 = now();
        for (long i = 0; i < reps; i++) { if (once) zchg_sign_with(SK, m, n, o); else zchg_sign_statement(key, 32, m, n, o); }
        double t = now() - t0, x = reps / t;
        if (x > best) best = x;
    }
    return best;
}

static void stats(void) {
    const char *key = "stats-secret";
    uint8_t m[64], o0[32], o1[32];
    double sum = 0, mn = 1, mx = 0; long cnt = 0;
    for (int t = 0; t < 200; t++) {
        fill(m, 64); zchg_sign_statement(key, strlen(key), m, 64, o0);
        for (int b = 0; b < 512; b++) {
            m[b / 8] ^= (uint8_t)(1 << (b % 8)); zchg_sign_statement(key, strlen(key), m, 64, o1); m[b / 8] ^= (uint8_t)(1 << (b % 8));
            double x = pop256(o0, o1) / 256.0; sum += x; cnt++; if (x < mn) mn = x; if (x > mx) mx = x;
        }
    }
    double ks = 0, kmn = 1, kmx = 0; long kc = 0;
    for (int t = 0; t < 200; t++) {
        char k[16]; fill((uint8_t *)k, 16); fill(m, 64);
        zchg_sign_statement(k, 16, m, 64, o0);
        for (int b = 0; b < 128; b++) {
            k[b / 8] ^= (char)(1 << (b % 8)); zchg_sign_statement(k, 16, m, 64, o1); k[b / 8] ^= (char)(1 << (b % 8));
            double x = pop256(o0, o1) / 256.0; ks += x; kc++; if (x < kmn) kmn = x; if (x > kmx) kmx = x;
        }
    }
    static long ones[256]; memset(ones, 0, sizeof ones);
    const long N = 100000;
    for (long i = 0; i < N; i++) {
        uint8_t c[8]; for (int j = 0; j < 8; j++) c[j] = (uint8_t)(i >> (8 * j));
        zchg_sign_statement(key, strlen(key), c, 8, o0);
        for (int b = 0; b < 256; b++) ones[b] += (o0[b / 8] >> (b % 8)) & 1;
    }
    double worst = 0;
    for (int b = 0; b < 256; b++) { double d = (double)ones[b] / N - 0.5; if (d < 0) d = -d; if (d > worst) worst = d; }
    printf("  avalanche %.4f (min %.3f max %.3f)  key %.4f (min %.3f max %.3f)  worst bit bias %.4f\n",
           sum / cnt, mn, mx, ks / kc, kmn, kmx, worst);
}

static void wipe(const char *d) {
    DIR *dd = opendir(d); if (!dd) return;
    struct dirent *e; char p[4096];
    while ((e = readdir(dd))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    closedir(dd); rmdir(d);
}
static double store_rate(const char *sec, int per, int stmts) {
    const char *dir = "/tmp/hdgl_bench_sign";
    wipe(dir);
    zchg_store_t st; zchg_store_open(&st, dir, sec, sec ? strlen(sec) : 0);
    char k[32], v[64]; int id = 0;
    double t0 = now();
    for (int s = 0; s < stmts; s++) {
        zchg_store_batch_begin(&st);
        for (int i = 0; i < per; i++) { snprintf(k, 32, "t/%d", id); snprintf(v, 64, "{\"i\":%d}", id); id++; zchg_store_put(&st, k, "t", NULL, v, strlen(v)); }
        zchg_store_batch_end(&st);
    }
    double t = now() - t0;
    zchg_store_close(&st); wipe(dir);
    return stmts / t;
}

int main(void) {
    setenv("HDGL_QUIET", "1", 1);
    size_t sizes[4] = { 64, 256, 4096, 1 << 20 };
    uint8_t *m = malloc(1 << 20); fill(m, 1 << 20);
    SK = zchg_sign_key_new("bench-secret-32-bytes-long-key!!", 32);
    printf("one statement signed, one core (best of 5):\n");
    printf("  %-8s %26s %26s\n", "size", "secret taken in each call", "secret taken in once");
    for (int i = 0; i < 4; i++) {
        double a = rate(0, m, sizes[i]), b = rate(1, m, sizes[i]);
        char lab[32]; if (sizes[i] >= 1024) snprintf(lab, 32, "%zu KiB", sizes[i] / 1024); else snprintf(lab, 32, "%zu B", sizes[i]);
        printf("  %-8s %12.0f/s %7.0fMB/s %12.0f/s %7.0fMB/s\n", lab, a, a * sizes[i] / 1e6, b, b * sizes[i] / 1e6);
    }
    free(m); zchg_sign_key_free(SK);
    printf("\nstatistics (ideal: avalanche and key 0.5000, bias near 0; 100k samples give ~0.0016 noise per bit):\n");
    stats();
    printf("\nstore, statements of 10 inserts, signs on vs off:\n");
    double on = 0, off = 0;
    for (int r = 0; r < 3; r++) { double a = store_rate("bench", 10, 20000), b = store_rate(NULL, 10, 20000); if (a > on) on = a; if (b > off) off = b; }
    printf("  signs on %.0f statements/s, off %.0f statements/s (signing costs %.1f%%)\n", on, off, 100.0 * (off - on) / off);
    return 0;
}
