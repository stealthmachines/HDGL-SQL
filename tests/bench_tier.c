/*
 * bench_tier.c - v0.6 (Spiral8): what the snapshot and the tiers cost and buy.
 *   open + first query of a table of N rows: full open vs snap.hdgl
 *   point reads with every body in S+ vs a budget of 1/16 of the data
 */
#define _GNU_SOURCE
#include "zchg_store.h"
#include "hdgl_sql.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DIR_ "/tmp/hdgl_bench_tier"
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void wipe(void) {
    DIR *d = opendir(DIR_); if (!d) return;
    struct dirent *e; char p[512];
    while ((e = readdir(d))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", DIR_, e->d_name); unlink(p); }
    closedir(d); rmdir(DIR_);
}
static int cb(void *u, int n, char **v, char **c) { (void)n; (void)c; snprintf((char *)u, 128, "%s", v[0] ? v[0] : "NULL"); return 0; }
static double open_query(const char *verify, char *out, double *t_open) {
    if (verify) setenv("HDGL_VERIFY_ALL", "1", 1); else unsetenv("HDGL_VERIFY_ALL");
    double t0 = now();
    hdgl_db *db; hdgl_open(DIR_, "bench", &db);
    *t_open = now() - t0;
    hdgl_exec(db, "SELECT SUM(v) FROM t WHERE g = 3", cb, out, NULL);
    double t = now() - t0;
    double t1 = now();
    if (getenv("BT_V")) { zchg_tier_stats_t ts; zchg_store_tier_stats(hdgl_store(db), &ts); fprintf(stderr, "query %.0f ms, faults %llu, hot %zu\n", (t1 - t0 - *t_open) * 1e3, (unsigned long long)ts.faults, ts.hot_bytes); }
    hdgl_close(db);
    if (getenv("BT_V")) fprintf(stderr, "close %.0f ms\n", (now() - t1) * 1e3);
    return t;
}

int main(int argc, char **argv) {
    setenv("HDGL_QUIET", "1", 1);
    int N = argc > 1 ? atoi(argv[1]) : 1000000;
    wipe();
    hdgl_db *db; hdgl_open(DIR_, "bench", &db);
    hdgl_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER, s TEXT)", NULL, NULL, NULL);
    hdgl_stmt *ins; hdgl_prepare(db, "INSERT INTO t VALUES (?, ?, ?, ?)", &ins, NULL);
    hdgl_exec(db, "BEGIN", NULL, NULL, NULL);
    for (int i = 0; i < N; i++) {
        char s[64]; snprintf(s, sizeof s, "row number %d of the bench table", i);
        hdgl_bind_int(ins, 1, i); hdgl_bind_int(ins, 2, i % 10); hdgl_bind_int(ins, 3, i); hdgl_bind_text(ins, 4, s, -1);
        hdgl_step(ins); hdgl_reset(ins);
    }
    hdgl_exec(db, "COMMIT", NULL, NULL, NULL);
    hdgl_finalize(ins);
    char r[128];
    hdgl_exec(db, "SELECT SUM(v) FROM t WHERE g = 3", cb, r, NULL);   /* the column snapshot exists at close */
    double t0 = now();
    hdgl_close(db);
    double t_close = now() - t0;

    char a[128], b[128]; double oa, ob;
    double full = open_query("1", a, &oa);
    double fast = open_query(NULL, b, &ob);
    printf("%d rows: close with checkpoint %.0f ms\n", N, t_close * 1e3);
    printf("  open + first SELECT SUM: full open %.0f ms (open %.0f ms) | from snap.hdgl %.0f ms (open %.0f ms) | %s %s\n",
           full * 1e3, oa * 1e3, fast * 1e3, ob * 1e3, a, strcmp(a, b) ? "DIFFERENT" : "same answer");

    /* point reads by key: all in S+ vs a budget */
    zchg_store_t st;
    zchg_store_open(&st, DIR_, "bench", 5);
    char k[32]; unsigned x = 1; volatile size_t sink = 0;
    zchg_store_prefetch_type(&st, "t");
    zchg_tier_stats_t ts; zchg_store_tier_stats(&st, &ts);
    size_t all = ts.hot_bytes;
    t0 = now();
    for (int i = 0; i < 1000000; i++) { x = x * 1103515245u + 12345u; snprintf(k, sizeof k, "t/%u", (x >> 4) % (unsigned)N); zchg_store_record_t *rr = zchg_store_get(&st, k); sink += rr ? rr->payload_len : 0; }
    double hot = now() - t0;
    zchg_store_set_hot_budget(&st, all / 16);
    t0 = now();
    for (int i = 0; i < 1000000; i++) {
        x = x * 1103515245u + 12345u; snprintf(k, sizeof k, "t/%u", (x >> 4) % (unsigned)N);
        zchg_store_record_t *rr = zchg_store_get(&st, k); sink += rr ? rr->payload_len : 0;
        if ((i & 1023) == 1023) zchg_store_echo(&st);
    }
    double cold = now() - t0;
    zchg_store_tier_stats(&st, &ts);
    printf("  random get: all %zu MB in S+ %.2f M/s | budget %zu MB (1/16) %.2f M/s, %llu faults, %llu evictions\n",
           all >> 20, 1.0 / hot, (all / 16) >> 20, 1.0 / cold, (unsigned long long)ts.faults, (unsigned long long)ts.evictions);
    zchg_store_close(&st);
    wipe();
    return 0;
}
