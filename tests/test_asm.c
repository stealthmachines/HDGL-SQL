/* test_asm.c - the hand-written x86-64 store (asm/hdgl_store.asm) against the
 * C store: the same operations must leave byte-identical strand files and an
 * identical signs.hdgl, and each must open the other's database. */
#define _GNU_SOURCE
#include "zchg_store.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void *hz_open(const char *dir, const char *secret, size_t slen, uint32_t strands);
void  hz_close(void *h);
int   hz_put(void *h, const char *key, const char *type, const char *ref, const char *json, size_t jlen);
int   hz_del(void *h, const char *key);
int   hz_get(void *h, const char *key, const char **json, size_t *jlen);
void  hz_begin(void *h);
int   hz_end(void *h);
int   hz_flush(void *h);
int   hz_state(void *h);
uint64_t hz_live(void *h);
extern uint64_t hz_clock_ms;

/* the C store reads the clock through clock_gettime: give both one time */
static uint64_t fixed_ms = 1765900000123ULL;
int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t c, struct timespec *ts) {
    (void)c; ts->tv_sec = (time_t)(fixed_ms / 1000); ts->tv_nsec = (long)(fixed_ms % 1000) * 1000000L; return 0;
}

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const char *SEC = "asm-vs-c-secret";
static const char *DC = "/tmp/hdgl_asm_c", *DA = "/tmp/hdgl_asm_a";

static void wipe(const char *d) {
    DIR *dd = opendir(d); if (!dd) return;
    struct dirent *e; char p[4096];
    while ((e = readdir(dd))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    closedir(dd); rmdir(d);
}
static unsigned char *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); *n = 0; if (!f) return NULL;
    fseek(f, 0, SEEK_END); long l = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc(l > 0 ? (size_t)l : 1);
    *n = fread(b, 1, (size_t)l, f); fclose(f); return b;
}
static int same_dirs(const char *a, const char *b) {
    DIR *dd = opendir(a); struct dirent *e; int files = 0, same = 1; char pa[4096], pb[4096];
    while ((e = readdir(dd))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "snap.hdgl")) continue;   /* v0.6: the C build's checkpoint */
        snprintf(pa, sizeof pa, "%s/%s", a, e->d_name); snprintf(pb, sizeof pb, "%s/%s", b, e->d_name);
        size_t na, nb; unsigned char *x = slurp(pa, &na), *y = slurp(pb, &nb);
        if (!y || na != nb || memcmp(x, y, na)) {
            same = 0; fprintf(stderr, "  differs: %s (%zu vs %zu bytes)", e->d_name, na, nb);
            if (y && na == nb) for (size_t i = 0; i < na; i++) if (x[i] != y[i]) { fprintf(stderr, " first at %zu", i); break; }
            fputc('\n', stderr);
        }
        free(x); free(y); files++;
    }
    closedir(dd);
    return same && files > 0 ? files : 0;
}

/* one random operation, applied to both stores */
static unsigned long rs = 1;
static unsigned rnd(void) { rs = rs * 6364136223846793005UL + 1442695040888963407UL; return (unsigned)(rs >> 33); }
static char bigkey[1200];
static void op(zchg_store_t *c, void *a, int maxkey) {
    char key[64], json[600];
    const char *types[4] = { "users", "posts", "t", "a_type_name_of_31_characters_xx" };
    const char *refs[3] = { NULL, "", "9e3779b97f4a7c15" };
    unsigned r = rnd() % 100;
    const char *k = key;
    snprintf(key, sizeof key, "%s/%u", types[rnd() % 4], rnd() % (unsigned)maxkey);
    if (r == 99) k = bigkey;
    if (r < 22) {
        int rc1 = zchg_store_delete(c, k), rc2 = hz_del(a, k);
        CHECK(rc1 == rc2, "delete %s: C %d asm %d", k, rc1, rc2);
        return;
    }
    int jl = snprintf(json, sizeof json, "{\"v\":%u,\"s\":\"", rnd());
    int pad = (int)(rnd() % 400);
    for (int i = 0; i < pad; i++) json[jl++] = (char)('a' + (i * 7 + pad) % 26);
    json[jl++] = '"'; json[jl++] = '}'; json[jl] = 0;
    const char *t = types[rnd() % 4], *rf = refs[rnd() % 3];
    int rc1 = zchg_store_put(c, k, t, rf, json, (size_t)jl), rc2 = hz_put(a, k, t, rf, json, (size_t)jl);
    CHECK(rc1 == rc2, "put %s: C %d asm %d", k, rc1, rc2);
}
static void run(zchg_store_t *c, void *a, int n, int maxkey) {
    for (int i = 0; i < n; ) {
        int stmt = (rnd() % 3 == 0) ? 1 : 1 + (int)(rnd() % 60);
        if (stmt > 1) { zchg_store_batch_begin(c); hz_begin(a); }
        for (int j = 0; j < stmt && i < n; j++, i++) { if (rnd() % 7 == 0) fixed_ms++; hz_clock_ms = fixed_ms; op(c, a, maxkey); }
        if (stmt > 1) { int x = zchg_store_batch_end(c), y = hz_end(a); CHECK(x == y, "batch end %d %d", x, y); }
    }
}
static int c_live(zchg_store_t *st) { int n = 0; for (uint32_t i = 0; i < st->index_cap; i++) if (st->index[i] && !st->index[i]->deleted) n++; return n; }

/* every live row of the C store, read back through the asm store */
static int compare_rows(zchg_store_t *c, void *a) {
    int bad = 0;
    for (uint32_t i = 0; i < c->index_cap; i++) {
        zchg_store_record_t *r = c->index[i];
        if (!r || r->deleted || !r->key) continue;
        zchg_store_touch(c, r);                                  /* v0.6: a body in S- comes back */
        const char *j; size_t jl;
        if (!hz_get(a, r->key, &j, &jl) || jl != r->payload_len || memcmp(j, r->payload, jl)) {
            if (strlen(r->key) == ZCHG_STORE_KEY_MAX) continue;   /* a key cut to 1024 in its frame: found by address only, in either build */
            bad++; if (bad < 4) fprintf(stderr, "  row %s: %s\n", r->key, hz_get(a, r->key, &j, &jl) ? "differs" : "missing");
        }
    }
    if ((uint64_t)c_live(c) != hz_live(a)) { bad++; fprintf(stderr, "  live C %d asm %llu\n", c_live(c), (unsigned long long)hz_live(a)); }
    return bad;
}
static void flip(const char *p, off_t at) {
    int fd = open(p, O_RDWR); unsigned char ch;
    if (pread(fd, &ch, 1, at) == 1) { ch ^= 0x10; if (pwrite(fd, &ch, 1, at) != 1) perror("pwrite"); }
    close(fd);
}

int main(int argc, char **argv) {
    setenv("HDGL_QUIET", "1", 1);
    int seeds = argc > 1 ? atoi(argv[1]) : 5;
    memset(bigkey, 'K', sizeof bigkey - 1); memcpy(bigkey, "users/", 6);
    uint32_t last = 8;
    for (int seed = 1; seed <= seeds; seed++) {
        rs = (unsigned long)seed * 2654435761UL;
        uint32_t strands = (seed % 3 == 0) ? 16 : 8;
        last = strands;
        wipe(DC); wipe(DA);
        zchg_store_t c; void *a;
        hz_clock_ms = fixed_ms;
        CHECK(zchg_store_open_ex(&c, DC, SEC, strlen(SEC), strands, 0, 0, 1) == 0, "C open");
        a = hz_open(DA, SEC, strlen(SEC), strands);
        CHECK(a && hz_state(a) == 1, "asm open new");
        run(&c, a, 3000, 400);
        /* a statement big enough to be written early, unsigned, before its sign */
        zchg_store_batch_begin(&c); hz_begin(a);
        for (int i = 0; i < 4000; i++) op(&c, a, 100000);
        zchg_store_batch_end(&c); hz_end(a);
        CHECK(compare_rows(&c, a) == 0, "seed %d: rows differ in memory", seed);
        zchg_store_close(&c); hz_close(a);
        CHECK(same_dirs(DC, DA), "seed %d: files differ after first run", seed);

        /* each opens the other's database */
        CHECK(zchg_store_open_ex(&c, DA, SEC, strlen(SEC), strands, 0, 0, 1) == 0 && zchg_store_seal_state(&c) == 1, "C opens asm db");
        a = hz_open(DC, SEC, strlen(SEC), strands);
        CHECK(a && hz_state(a) == 1, "asm opens C db");
        CHECK(compare_rows(&c, a) == 0, "seed %d: cross-open rows differ", seed);
        zchg_store_close(&c); hz_close(a);

        /* reopen each its own and keep going (authority carries across a reopen) */
        CHECK(zchg_store_open_ex(&c, DC, SEC, strlen(SEC), strands, 0, 0, 1) == 0, "C reopen");
        a = hz_open(DA, SEC, strlen(SEC), strands);
        run(&c, a, 1500, 600);
        CHECK(compare_rows(&c, a) == 0, "seed %d: rows differ after reopen", seed);
        zchg_store_close(&c); hz_close(a);
        int nf = same_dirs(DC, DA);
        CHECK(nf, "seed %d: files differ after reopen run", seed);
        fprintf(stderr, "seed %d: %u strands, %d files identical\n", seed, strands, nf);
    }

    /* one altered byte: nothing loads, writes refused */
    char p[512]; snprintf(p, sizeof p, "%s/strand_3_tetrahedron.hdgl", DA);
    struct stat st; stat(p, &st);
    flip(p, st.st_size / 2);
    void *a = hz_open(DA, SEC, strlen(SEC), last);
    CHECK(a && hz_state(a) == -1 && hz_live(a) == 0, "asm: altered byte refused");
    CHECK(hz_put(a, "x/1", "x", NULL, "{}", 2) == -5, "asm: write refused");
    hz_close(a);
    flip(p, st.st_size / 2);
    a = hz_open(DA, SEC, strlen(SEC), last);
    CHECK(a && hz_state(a) == 1, "asm: flipped back, state %d", hz_state(a));
    hz_close(a);
    a = hz_open(DA, "wrong", 5, last);
    CHECK(a && hz_state(a) == -1 && hz_live(a) == 0, "asm: wrong secret refused");
    hz_close(a);

    /* a crash inside a statement: the statement is cut off on open */
    a = hz_open(DA, SEC, strlen(SEC), last);
    uint64_t live = hz_live(a); hz_close(a);
    off_t before = 0; for (int s = 0; s < 8 && last == 8; s++) { char q[512];
        static const char *nm[8] = {"point","line","triangle","tetrahedron","pentachoron","hexacross","heptacube","octacube"};
        snprintf(q, sizeof q, "%s/strand_%d_%s.hdgl", DA, s, nm[s]); stat(q, &st); before += st.st_size; }
    pid_t pid = fork();
    if (pid == 0) {
        void *x = hz_open(DA, SEC, strlen(SEC), last); hz_begin(x);
        char k[32], v[300]; memset(v, 'v', sizeof v); v[sizeof v - 1] = 0;
        for (int i = 0; i < 30000; i++) { snprintf(k, sizeof k, "crash/%d", i); hz_put(x, k, "crash", NULL, v, strlen(v)); }
        _exit(0);
    }
    int ws; waitpid(pid, &ws, 0);
    a = hz_open(DA, SEC, strlen(SEC), last);
    CHECK(a && hz_state(a) == 1 && hz_live(a) == live, "asm: crashed statement cut off (%llu vs %llu)", (unsigned long long)hz_live(a), (unsigned long long)live);
    hz_close(a);
    zchg_store_t c;
    CHECK(zchg_store_open_ex(&c, DA, SEC, strlen(SEC), last, 0, 0, 1) == 0 && zchg_store_seal_state(&c) == 1, "C opens after asm crash recovery");
    zchg_store_close(&c);
    (void)before;

    /* the sign log removed: both refuse, nothing cut */
    { char sp[512]; snprintf(sp, sizeof sp, "%s/signs.hdgl", DA);
      size_t n; unsigned char *keep = slurp(sp, &n);
      unlink(sp);
      a = hz_open(DA, SEC, strlen(SEC), last);
      CHECK(a && hz_state(a) == -1 && hz_live(a) == 0, "asm: missing sign log refused");
      hz_close(a);
      FILE *f = fopen(sp, "wb"); fwrite(keep, 1, n, f); fclose(f); free(keep);
      a = hz_open(DA, SEC, strlen(SEC), last);
      CHECK(a && hz_state(a) == 1 && hz_live(a) == live, "asm: sign log back, all loads");
      hz_close(a); }

    /* a crash in the first statement of a new store: cut off by both */
    wipe(DA);
    pid = fork();
    if (pid == 0) {
        void *x = hz_open(DA, SEC, strlen(SEC), 8); hz_begin(x);
        char k[32], v[300]; memset(v, 'v', sizeof v); v[sizeof v - 1] = 0;
        for (int i = 0; i < 30000; i++) { snprintf(k, sizeof k, "crash/%d", i); hz_put(x, k, "crash", NULL, v, strlen(v)); }
        _exit(0);
    }
    waitpid(pid, &ws, 0);
    a = hz_open(DA, SEC, strlen(SEC), 8);
    CHECK(a && hz_state(a) == 1 && hz_live(a) == 0, "asm: crashed first statement cut off");
    hz_put(a, "x/1", "x", NULL, "{}", 2);
    hz_close(a);
    CHECK(zchg_store_open_ex(&c, DA, SEC, strlen(SEC), 8, 0, 0, 1) == 0 && zchg_store_seal_state(&c) == 1, "C opens after asm cut a first statement");
    zchg_store_close(&c);

    /* every bit of a small store flipped, one at a time: C and asm give the
     * same answer (refused, or whole trailing statements cut) and leave the
     * same files */
    {
        wipe(DA); wipe(DC);
        hz_clock_ms = fixed_ms;
        a = hz_open(DA, SEC, strlen(SEC), 8);
        for (int i = 0; i < 5; i++) {
            hz_begin(a);
            for (int j = 0; j < 3; j++) { char k[32], v[64]; snprintf(k, sizeof k, "f/%d", 3 * i + j); snprintf(v, sizeof v, "{\"i\":%d}", 3 * i + j); hz_put(a, k, "f", NULL, v, strlen(v)); }
            hz_end(a);
        }
        hz_close(a);
        static const char *nm[8] = {"point","line","triangle","tetrahedron","pentachoron","hexacross","heptacube","octacube"};
        char fp[9][512]; unsigned char *orig[9]; size_t ol[9];
        for (int s = 0; s < 9; s++) {
            if (s < 8) snprintf(fp[s], sizeof fp[s], "%s/strand_%d_%s.hdgl", DA, s, nm[s]); else snprintf(fp[s], sizeof fp[s], "%s/signs.hdgl", DA);
            orig[s] = slurp(fp[s], &ol[s]);
        }
        int agree = 1, refused = 0, rolled = 0, tried = 0;
        for (int s = 0; s < 9; s++) for (size_t at = 0; at < ol[s]; at++) for (int bit = 0; bit < 8; bit++) {
            char pc[9][512];
            mkdir(DC, 0755);
            for (int r = 0; r < 9; r++) {
                unsigned char *g = malloc(ol[r] ? ol[r] : 1); memcpy(g, orig[r], ol[r]);
                if (r == s) g[at] ^= (unsigned char)(1 << bit);
                FILE *f = fopen(fp[r], "wb"); fwrite(g, 1, ol[r], f); fclose(f);
                snprintf(pc[r], sizeof pc[r], "%s/%s", DC, strrchr(fp[r], '/') + 1);
                f = fopen(pc[r], "wb"); fwrite(g, 1, ol[r], f); fclose(f);
                free(g);
            }
            tried++;
            a = hz_open(DA, SEC, strlen(SEC), 8);
            int sa = hz_state(a); uint64_t la = hz_live(a); hz_close(a);
            zchg_store_open_ex(&c, DC, SEC, strlen(SEC), 8, 0, 0, 1);
            int sc = zchg_store_seal_state(&c); uint64_t lc = 0;
            for (uint32_t i = 0; i < c.index_cap; i++) if (c.index[i] && !c.index[i]->deleted) lc++;
            zchg_store_close(&c);
            if (sa != sc || la != lc || !same_dirs(DC, DA)) { agree = 0; if (agree == 0 && tried < 50) fprintf(stderr, "  flip %d/%zu/%d: asm %d %llu, C %d %llu\n", s, at, bit, sa, (unsigned long long)la, sc, (unsigned long long)lc); }
            if (sa == -1) refused++; else if (la < 15) rolled++;
            if (sa == 1 && (s < 8 || la % 3 || la >= 15)) agree = 0;
            wipe(DC);
        }
        for (int r = 0; r < 9; r++) free(orig[r]);
        fprintf(stderr, "bit flips: %d tried, %d refused, %d cut whole statements, C and asm %s\n", tried, refused, rolled, agree ? "agree on every one" : "DISAGREE");
        CHECK(agree, "asm and C agree on every flipped bit");
    }
    /* secrets of every length from 1 to 41 bytes (whole 8-byte words, a
     * partial last word, several words): the same files, each opens the other */
    for (size_t sl = 1; sl <= 41; sl++) {
        char sec[48]; for (size_t i = 0; i < sl; i++) sec[i] = (char)('a' + (i * 7 + sl) % 26);
        wipe(DC); wipe(DA);
        zchg_store_t c; void *x;
        CHECK(zchg_store_open_ex(&c, DC, sec, sl, 8, 0, 0, 1) == 0, "C open (secret %zu)", sl);
        x = hz_open(DA, sec, sl, 8);
        for (int i = 0; i < 40; i++) {
            char k[32], v[96]; snprintf(k, sizeof k, "s/%d", i); int vl = snprintf(v, sizeof v, "{\"i\":%d,\"t\":\"%.*s\"}", i, i % 37, "abcdefghijklmnopqrstuvwxyz0123456789");
            if (i % 5 == 0) { zchg_store_batch_begin(&c); hz_begin(x); }
            zchg_store_put(&c, k, "s", NULL, v, (size_t)vl); hz_put(x, k, "s", NULL, v, (size_t)vl);
            if (i % 5 == 4) { zchg_store_batch_end(&c); hz_end(x); }
        }
        zchg_store_close(&c); hz_close(x);
        CHECK(same_dirs(DC, DA), "secret of %zu bytes: files differ", sl);
        CHECK(zchg_store_open_ex(&c, DA, sec, sl, 8, 0, 0, 1) == 0 && zchg_store_seal_state(&c) == 1, "secret %zu: C opens asm db", sl);
        zchg_store_close(&c);
        x = hz_open(DC, sec, sl, 8);
        CHECK(x && hz_state(x) == 1 && hz_live(x) == 40, "secret %zu: asm opens C db", sl);
        hz_close(x);
        sec[sl - 1] ^= 1;
        x = hz_open(DC, sec, sl, 8);
        CHECK(x && hz_state(x) == -1, "secret %zu: one bit off refused", sl);
        hz_close(x);
    }
    fprintf(stderr, "secrets of 1..41 bytes: C and asm files identical, each opens the other\n");
    wipe(DC); wipe(DA);
    printf("%d asm checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
