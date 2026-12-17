/* bench_asm.c - raw store speed, hand-written asm vs C, same operations */
#define _GNU_SOURCE
#include "zchg_store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
void *hz_open(const char *, const char *, size_t, uint32_t); void hz_close(void *);
int hz_put(void *, const char *, const char *, const char *, const char *, size_t);
int hz_get(void *, const char *, const char **, size_t *); void hz_begin(void *); int hz_end(void *);
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
#define N 500000
static char keys[N][24];
int main(void) {
    setenv("HDGL_QUIET", "1", 1);
    const char *S = "bench-secret", *json = "{\"name\":\"someone\",\"age\":42,\"city\":\"oslo\",\"score\":17.5}";
    size_t jl = strlen(json);
    for (int i = 0; i < N; i++) snprintf(keys[i], 24, "users/%d", i);
    for (int round = 0; round < 3; round++) {
        if (system("rm -rf /tmp/bA /tmp/bC")) {}
        double t0 = now(); zchg_store_t c; zchg_store_open(&c, "/tmp/bC", S, strlen(S));
        for (int b = 0; b < N; b += 1000) { zchg_store_batch_begin(&c); for (int i = b; i < b + 1000; i++) zchg_store_put(&c, keys[i], "users", NULL, json, jl); zchg_store_batch_end(&c); }
        double t1 = now(); long hit = 0;
        for (int r = 0; r < 4; r++) for (int i = 0; i < N; i++) hit += zchg_store_get(&c, keys[((long)i * 7919) % N]) != NULL;
        double t2 = now(); zchg_store_close(&c);
        double t3 = now(); zchg_store_open(&c, "/tmp/bC", S, strlen(S)); double t4 = now(); zchg_store_close(&c);
        void *a = hz_open("/tmp/bA", S, strlen(S), 8);
        double u0 = now();
        for (int b = 0; b < N; b += 1000) { hz_begin(a); for (int i = b; i < b + 1000; i++) hz_put(a, keys[i], "users", NULL, json, jl); hz_end(a); }
        double u1 = now(); long hit2 = 0; const char *j; size_t l;
        for (int r = 0; r < 4; r++) for (int i = 0; i < N; i++) hit2 += hz_get(a, keys[((long)i * 7919) % N], &j, &l);
        double u2 = now(); hz_close(a);
        double u3 = now(); a = hz_open("/tmp/bA", S, strlen(S), 8); double u4 = now(); hz_close(a);
        printf("C   put %6.0fk/s  get %6.0fk/s  open+verify %5.0f ms   (%ld)\n", N / (t1 - t0) / 1e3, 4.0 * N / (t2 - t1) / 1e3, (t4 - t3) * 1e3, hit);
        printf("asm put %6.0fk/s  get %6.0fk/s  open+verify %5.0f ms   (%ld)\n", N / (u1 - u0) / 1e3, 4.0 * N / (u2 - u1) / 1e3, (u4 - u3) * 1e3, hit2);
    }
    return 0;
}
