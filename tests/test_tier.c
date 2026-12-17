/*
 * test_tier.c - v0.6 (Spiral8): S+/S- tiering with ECHO, the TRACE_COMMIT
 * checkpoint (snap.hdgl) and its block marks, and Cassini parity epochs
 * (one writer thread, lock-free readers).
 */
#define _GNU_SOURCE
#include "zchg_store.h"
#include "hdgl_sql.h"
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int checks = 0, fails = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define DIR_ "/tmp/hdgl_test_tier"
#define SEC  "tier-secret"

static void wipe(const char *d) {
    DIR *dd = opendir(d); if (!dd) return;
    struct dirent *e; char p[1024];
    while ((e = readdir(dd))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    closedir(dd); rmdir(d);
}
static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static off_t fsize(const char *p) { struct stat st; return stat(p, &st) == 0 ? st.st_size : -1; }
static void flip(const char *p, off_t at) {
    int fd = open(p, O_RDWR); unsigned char c;
    if (pread(fd, &c, 1, at) == 1) { c ^= 0x04; if (pwrite(fd, &c, 1, at) != 1) perror("pwrite"); }
    close(fd);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int body_of(int i, int gen, char *v, size_t n) {
    return snprintf(v, n, "{\"i\":%d,\"g\":%d,\"pad\":\"%0*d\"}", i, gen, 20 + i % 60, i);
}
static void put_rows(zchg_store_t *st, int from, int to, int gen, int batch) {
    char k[32], v[160];
    if (batch) zchg_store_batch_begin(st);
    for (int i = from; i < to; i++) {
        snprintf(k, sizeof k, "r/%d", i);
        int vl = body_of(i, gen, v, sizeof v);
        zchg_store_put(st, k, i % 3 ? "r" : "q", NULL, v, (size_t)vl);
    }
    if (batch) zchg_store_batch_end(st);
}
/* every row i in [0, n) reads back with generation gen (or deleted if i % del == 0) */
static int rows_ok(zchg_store_t *st, int n, int gen, int del) {
    char k[32], v[160];
    for (int i = 0; i < n; i++) {
        snprintf(k, sizeof k, "r/%d", i);
        zchg_store_record_t *r = zchg_store_get(st, k);
        if (del && i % del == 0) { if (r) return 0; continue; }
        int vl = body_of(i, gen, v, sizeof v);
        if (!r || r->payload_len != (size_t)vl || memcmp(r->payload, v, (size_t)vl)) return 0;
    }
    return 1;
}
static int open_s(zchg_store_t *st) { return zchg_store_open(st, DIR_, SEC, strlen(SEC)); }
static int strand_path(char *p, size_t n, int s) {
    static const char *nm[8] = { "point", "line", "triangle", "tetrahedron", "pentachoron", "hexacross", "heptacube", "octacube" };
    return snprintf(p, n, "%s/strand_%d_%s.hdgl", DIR_, s, nm[s]);
}

/* ---------------------------------------------------------------- epochs */
typedef struct { zchg_store_t *st; int n; atomic_int stop; atomic_long reads, bad; } share_t;
static void *reader(void *u) {
    share_t *sh = (share_t *)u;
    unsigned x = (unsigned)(uintptr_t)pthread_self();
    char k[32];
    while (!atomic_load(&sh->stop)) {
        x = x * 1103515245u + 12345u;
        int i = (int)(x >> 8) % sh->n;
        snprintf(k, sizeof k, "r/%d", i);
        char *j = NULL; size_t jl = 0;
        int rc = zchg_store_get_copy(sh->st, k, &j, &jl);
        if (rc == 1) {   /* whatever generation it is, the body must be whole and its own */
            int ri = -1, g = -1; char v[160];
            if (sscanf(j, "{\"i\":%d,\"g\":%d", &ri, &g) != 2 || ri != i) atomic_fetch_add(&sh->bad, 1);
            else { int vl = body_of(i, g, v, sizeof v); if ((size_t)vl != jl || memcmp(v, j, jl)) atomic_fetch_add(&sh->bad, 1); }
        } else if (rc < 0) atomic_fetch_add(&sh->bad, 1);
        free(j);
        atomic_fetch_add(&sh->reads, 1);
    }
    return NULL;
}

int main(void) {
    setenv("HDGL_QUIET", "1", 1);
    unsetenv("HDGL_HOT_BUDGET"); unsetenv("HDGL_SNAP"); unsetenv("HDGL_VERIFY_ALL");
    zchg_store_t st; zchg_tier_stats_t ts;
    char p[512], sp[512];
    snprintf(sp, sizeof sp, "%s/snap.hdgl", DIR_);
    const int N = 20000;

    /* 1. S+/S-: a small budget evicts, every read faults back the same bytes */
    wipe(DIR_);
    CHECK(open_s(&st) == 0, "open");
    put_rows(&st, 0, N, 1, 1);
    for (int i = 0; i < 300; i++) put_rows(&st, i, i + 1, 1, 0);   /* autocommit rewrites, same body */
    zchg_store_set_hot_budget(&st, 64 * 1024);
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.hot_bytes <= 64 * 1024 && ts.evictions > 0 && ts.cold_records > 0, "budget: S+ %zu bytes, %llu evicted",
          ts.hot_bytes, (unsigned long long)ts.evictions);
    CHECK(rows_ok(&st, N, 1, 0), "every row reads back from S-");
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.faults >= (uint64_t)(N / 2), "rows faulted back (%llu)", (unsigned long long)ts.faults);
    zchg_store_echo(&st);
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.hot_bytes <= 64 * 1024, "ECHO brings S+ back under budget (%zu)", ts.hot_bytes);
    /* updates and deletes of cold rows */
    put_rows(&st, 0, N / 2, 2, 1);
    zchg_store_batch_begin(&st);
    char k[32];
    for (int i = 0; i < N; i += 7) { snprintf(k, sizeof k, "r/%d", i); zchg_store_delete(&st, k); }
    zchg_store_batch_end(&st);
    zchg_store_set_hot_budget(&st, 0);
    {
        int ok = 1; char v[160];
        for (int i = 0; i < N && ok; i++) {
            snprintf(k, sizeof k, "r/%d", i);
            zchg_store_record_t *r = zchg_store_get(&st, k);
            if (i % 7 == 0) { ok = r == NULL; continue; }
            int vl = body_of(i, i < N / 2 ? 2 : 1, v, sizeof v);
            ok = r && r->payload_len == (size_t)vl && !memcmp(r->payload, v, (size_t)vl);
        }
        CHECK(ok, "updates and deletes over cold rows");
    }
    size_t nq = 0; zchg_store_record_t **rows;
    size_t tq = zchg_store_type_rows(&st, "q", &rows);
    for (size_t i = 0; i < tq; i++) nq += !rows[i]->deleted;
    uint64_t vq = zchg_store_type_version(&st, "q"), vr = zchg_store_type_version(&st, "r");
    zchg_store_close(&st);

    /* 2. TRACE_COMMIT: close wrote snap.hdgl; the next open comes from it */
    CHECK(exists(sp), "close wrote snap.hdgl");
    double t0 = now();
    CHECK(open_s(&st) == 0 && zchg_store_seal_state(&st) == 1, "fast open matches");
    double t_fast = now() - t0;
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.fast_open == 1 && ts.hot_bytes == 0 && ts.cold_records > 0, "opened from the snapshot, every row in S-");
    CHECK(zchg_store_type_version(&st, "q") == vq && zchg_store_type_version(&st, "r") == vr, "type versions carried");
    tq = zchg_store_type_rows(&st, "q", &rows);
    size_t nq2 = 0; for (size_t i = 0; i < tq; i++) nq2 += !rows[i]->deleted;
    CHECK(nq2 == nq, "type rows carried (%zu vs %zu)", nq2, nq);
    {
        int ok = 1; char v[160];
        for (int i = 0; i < N && ok; i++) {
            snprintf(k, sizeof k, "r/%d", i);
            zchg_store_record_t *r = zchg_store_get(&st, k);
            if (i % 7 == 0) { ok = r == NULL; continue; }
            int vl = body_of(i, i < N / 2 ? 2 : 1, v, sizeof v);
            ok = r && r->payload_len == (size_t)vl && !memcmp(r->payload, v, (size_t)vl);
        }
        CHECK(ok, "every row the same after a fast open");
    }
    put_rows(&st, N, N + 500, 1, 1);
    zchg_store_close(&st);
    t0 = now();
    setenv("HDGL_VERIFY_ALL", "1", 1);
    CHECK(open_s(&st) == 0 && zchg_store_seal_state(&st) == 1, "full open matches");
    double t_full = now() - t0;
    unsetenv("HDGL_VERIFY_ALL");
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.fast_open == 0, "HDGL_VERIFY_ALL: the full open");
    CHECK(rows_ok(&st, N / 2, 2, 7), "full open: same rows");
    zchg_store_close(&st);
    printf("open of %d rows: full %.1f ms, from snap.hdgl %.1f ms\n", N, t_full * 1e3, t_fast * 1e3);

    /* 3. statements written without a snapshot (HDGL_SNAP=0, as v0.5 would):
     *    the next fast open checks and loads only those */
    CHECK(open_s(&st) == 0, "open");
    zchg_store_close(&st);                                    /* nothing changed: snapshot stays */
    setenv("HDGL_SNAP", "0", 1);
    CHECK(open_s(&st) == 0, "open without snapshots");
    put_rows(&st, 0, 100, 3, 1);
    put_rows(&st, 100, 110, 3, 0);
    zchg_store_close(&st);
    unsetenv("HDGL_SNAP");
    CHECK(open_s(&st) == 0 && zchg_store_seal_state(&st) == 1, "fast open with a tail");
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.fast_open == 1, "the tail did not stop the fast open");
    CHECK(rows_ok(&st, 110, 3, 0), "tail rows loaded");
    zchg_store_close(&st);

    /* 4. an altered byte before the snapshot: the fast open does not reread it,
     *    the block mark catches it the first time that block is read */
    CHECK(open_s(&st) == 0, "open");
    off_t at = -1;
    for (uint32_t i = 0; i < st.index_cap && at < 0; i++) {   /* a byte inside a live row's frame on strand 1 */
        zchg_store_record_t *r = st.index[i];
        if (r && !r->deleted && r->strand_id == 1 && r->frame_off > 3 * 4096) at = (off_t)(r->frame_off + r->frame_len - 3);
    }
    zchg_store_close(&st);
    strand_path(p, sizeof p, 1);
    CHECK(at > 0, "found a live frame");
    flip(p, at);
    CHECK(open_s(&st) == 0 && zchg_store_seal_state(&st) == 1, "fast open does not reread old bytes");
    {
        int failed = 0;
        for (int i = 0; i < N + 500; i++) { snprintf(k, sizeof k, "r/%d", i); zchg_store_record_t *r = zchg_store_get(&st, k); (void)r; }
        zchg_store_prefetch_type(&st, "r"); zchg_store_prefetch_type(&st, "q");
        failed = zchg_store_seal_state(&st) == -1;
        CHECK(failed, "the altered block is caught when read");
        CHECK(zchg_store_put(&st, "r/x", "r", NULL, "{}", 2) == ZCHG_ERR_SEAL, "then writes are refused");
    }
    zchg_store_close(&st);
    setenv("HDGL_VERIFY_ALL", "1", 1);
    CHECK(open_s(&st) == 0 && zchg_store_seal_state(&st) == -1, "the full open refuses it too");
    zchg_store_close(&st);
    unsetenv("HDGL_VERIFY_ALL");
    flip(p, at);
    CHECK(open_s(&st) == 0 && zchg_store_seal_state(&st) == 1 && rows_ok(&st, 110, 3, 0), "flipped back: all good");
    zchg_store_close(&st);

    /* 5. a damaged or stale snapshot is never used */
    flip(sp, fsize(sp) / 2);
    CHECK(open_s(&st) == 0 && zchg_store_seal_state(&st) == 1, "altered snapshot: full open");
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.fast_open == 0 && rows_ok(&st, 110, 3, 0), "altered snapshot ignored, rows intact");
    zchg_store_close(&st);                                    /* writes a good one again */
    CHECK(open_s(&st) == 0, "open"); zchg_store_tier_stats(&st, &ts);
    CHECK(ts.fast_open == 1, "a good snapshot again"); zchg_store_close(&st);
    CHECK(zchg_store_open(&st, DIR_, "not-the-secret", 14) == 0 && zchg_store_seal_state(&st) == -1, "wrong secret: nothing");
    zchg_store_tier_stats(&st, &ts);
    CHECK(ts.fast_open == 0, "wrong secret: snapshot not used");
    zchg_store_close(&st);
    {   /* signs.hdgl rolled back by whole records: the snapshot's statement is gone */
        char sg[512]; snprintf(sg, sizeof sg, "%s/signs.hdgl", DIR_);
        off_t full = fsize(sg);
        CHECK(truncate(sg, full - 60) == 0, "cut signs");
        CHECK(open_s(&st) == 0, "open after cut"); zchg_store_tier_stats(&st, &ts);
        CHECK(ts.fast_open == 0, "cut signs.hdgl: snapshot not used");
        zchg_store_close(&st);
    }

    /* 6. Cassini parity epochs: one writer thread, four lock-free readers */
    wipe(DIR_);
    CHECK(open_s(&st) == 0, "open");
    put_rows(&st, 0, 2000, 1, 1);
    CHECK(zchg_store_share(&st) == 0, "share");
    uint64_t a0, b0; int p0;
    zchg_store_epoch(&st, &a0, &b0, &p0);
    CHECK(a0 == 0 && b0 == 1 && p0 == 0, "epoch starts at (0, 1), N = +1");
    share_t sh; memset(&sh, 0, sizeof sh); sh.st = &st; sh.n = 6000;
    atomic_init(&sh.stop, 0); atomic_init(&sh.reads, 0); atomic_init(&sh.bad, 0);
    pthread_t th[4];
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, reader, &sh);
    zchg_store_set_hot_budget(&st, 32 * 1024);
    for (int g = 2; g < 40; g++) {                            /* rewrites, new rows (rehash), deletes, evictions */
        put_rows(&st, 0, 1500, g, 1);
        put_rows(&st, 2000 + (g - 2) * 100, 2000 + (g - 1) * 100, g, 1);
        put_rows(&st, g * 10, g * 10 + 20, g, 0);
        zchg_store_batch_begin(&st);
        for (int i = 1500 + g; i < 2000; i += 37) { snprintf(k, sizeof k, "r/%d", i); zchg_store_delete(&st, k); }
        zchg_store_batch_end(&st);
    }
    atomic_store(&sh.stop, 1);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    zchg_store_tier_stats(&st, &ts);
    uint64_t a1, b1; int p1;
    zchg_store_epoch(&st, &a1, &b1, &p1);
    uint64_t nN = b1 * b1 - a1 * b1 - a1 * a1;
    CHECK(atomic_load(&sh.bad) == 0, "readers saw only whole bodies (%ld bad of %ld)", atomic_load(&sh.bad), atomic_load(&sh.reads));
    CHECK(atomic_load(&sh.reads) > 1000, "readers ran (%ld reads)", atomic_load(&sh.reads));
    CHECK(ts.epoch_flips > 0 && (nN == 1 || nN == (uint64_t)-1) && p1 == (nN == 1 ? 0 : 1), "Cassini N = %s after %llu flips",
          nN == 1 ? "+1" : "-1", (unsigned long long)ts.epoch_flips);
    printf("epochs: %ld lock-free reads beside the writer, %llu parity flips, %llu evictions\n",
           atomic_load(&sh.reads), (unsigned long long)ts.epoch_flips, (unsigned long long)ts.evictions);
    zchg_store_close(&st);

    /* 7. SQL: column snapshots kept in snap.hdgl come back on the next open */
    wipe(DIR_);
    hdgl_db *db = NULL; char *err = NULL;
    CHECK(hdgl_open(DIR_, SEC, &db) == HDGL_OK, "sql open");
    hdgl_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, v REAL, big INTEGER)", NULL, NULL, &err); hdgl_free(err); err = NULL;
    hdgl_exec(db, "BEGIN", NULL, NULL, NULL);
    for (int i = 1; i <= 3000; i++) {
        char q[256];
        snprintf(q, sizeof q, "INSERT INTO t VALUES (%d, 'n%d', %d.5, %s)", i, i % 17, i, i == 7 ? "123456789012345678901234567890" : "NULL");
        hdgl_exec(db, q, NULL, NULL, NULL);
    }
    hdgl_exec(db, "COMMIT", NULL, NULL, NULL);
    hdgl_exec(db, "DELETE FROM t WHERE id % 11 = 0", NULL, NULL, NULL);
    const char *Q[] = { "SELECT COUNT(*), SUM(id), SUM(v), MAX(name) FROM t",
                        "SELECT name, COUNT(*) FROM t GROUP BY name ORDER BY name",
                        "SELECT big FROM t WHERE id = 7", "SELECT * FROM t WHERE id = 2999" };
    char *want[4];
    for (int i = 0; i < 4; i++) {
        hdgl_stmt *s = NULL; hdgl_prepare(db, Q[i], &s, NULL);
        size_t cap = 4096, n = 0; char *o = malloc(cap); o[0] = 0;
        while (hdgl_step(s) == HDGL_ROW) for (int c = 0; c < hdgl_column_count(s); c++) {
            const char *t = hdgl_column_text(s, c, NULL); n += (size_t)snprintf(o + n, cap - n, "%s|", t ? t : "NULL");
            if (n > cap - 200) { cap *= 2; o = realloc(o, cap); }
        }
        hdgl_finalize(s); want[i] = o;
    }
    hdgl_close(db);
    CHECK(hdgl_open(DIR_, SEC, &db) == HDGL_OK, "sql reopen");
    for (int i = 0; i < 4; i++) {
        hdgl_stmt *s = NULL; hdgl_prepare(db, Q[i], &s, NULL);
        size_t cap = 4096, n = 0; char *o = malloc(cap); o[0] = 0;
        while (hdgl_step(s) == HDGL_ROW) for (int c = 0; c < hdgl_column_count(s); c++) {
            const char *t = hdgl_column_text(s, c, NULL); n += (size_t)snprintf(o + n, cap - n, "%s|", t ? t : "NULL");
            if (n > cap - 200) { cap *= 2; o = realloc(o, cap); }
        }
        hdgl_finalize(s);
        CHECK(!strcmp(o, want[i]), "after reopen: %s", Q[i]);
        free(o);
    }
    zchg_store_tier_stats(hdgl_store(db), &ts);
    CHECK(ts.fast_open == 1 && ts.faults < 50, "queries answered from the kept column snapshot (%llu faults for 2700 rows)", (unsigned long long)ts.faults);
    hdgl_exec(db, "UPDATE t SET name = 'zz' WHERE id = 5", NULL, NULL, NULL);
    hdgl_close(db);
    CHECK(hdgl_open(DIR_, SEC, &db) == HDGL_OK, "sql reopen 2");
    {
        hdgl_stmt *s = NULL; hdgl_prepare(db, "SELECT name FROM t WHERE id = 5", &s, NULL);
        CHECK(hdgl_step(s) == HDGL_ROW && !strcmp(hdgl_column_text(s, 0, NULL), "zz"), "an update after the snapshot is seen");
        hdgl_finalize(s);
    }
    hdgl_close(db);
    for (int i = 0; i < 4; i++) free(want[i]);
    wipe(DIR_);

    printf("%d tier checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
