/* test_asm_sql.c - the SQL subset written in asm (asm/hdgl_sql.asm) against the
 * C front end (hdgl_exec) on the same random scripts: every statement must
 * succeed or fail in both, SELECTs must return the same rows, and at the end
 * both databases must hold the same live records (key, table, lattice parent,
 * JSON) and open in the other build. */
#define _GNU_SOURCE
#include "hdgl_sql.h"
#include "zchg_store.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void *hz_open(const char *dir, const char *secret, size_t slen, uint32_t strands);
void  hz_close(void *h);
int   hz_sql(void *h, const char *text);
int   hz_get(void *h, const char *key, const char **json, size_t *jlen);
int   hz_put(void *h, const char *key, const char *type, const char *ref, const char *json, size_t jlen);
int   hz_state(void *h);
uint64_t hz_live(void *h);
extern uint64_t hz_clock_ms;

static uint64_t fixed_ms = 1765900000123ULL;
int __wrap_clock_gettime(clockid_t c, struct timespec *ts) {
    (void)c; ts->tv_sec = (time_t)(fixed_ms / 1000); ts->tv_nsec = (long)(fixed_ms % 1000) * 1000000L; return 0;
}

static int fails = 0, checks = 0, verbose = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const char *SEC = "asm-sql-secret";
static const char *DC = "/tmp/hdgl_asql_c", *DA = "/tmp/hdgl_asql_a";

static void wipe(const char *d) {
    DIR *dd = opendir(d); if (!dd) return;
    struct dirent *e; char p[4096];
    while ((e = readdir(dd))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    closedir(dd); rmdir(d);
}

/* ---- output of each side, as lines ---- */
typedef struct { char *s; size_t n, cap; } buf;
static void bput(buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->s = realloc(b->s, b->cap); }
    memcpy(b->s + b->n, s, n); b->n += n; b->s[b->n] = 0;
}
static int c_row(void *u, int nc, char **v, char **names) {
    (void)names; buf *b = u;
    for (int i = 0; i < nc; i++) { if (i) bput(b, "|", 1); if (v[i]) bput(b, v[i], strlen(v[i])); }
    bput(b, "\n", 1);
    return 0;
}
static int cmpline(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
/* sorted lines, so that rows in another order still compare equal */
static char *sorted(const char *s) {
    char *t = strdup(s ? s : ""); size_t n = 0, cap = 16; char **l = malloc(cap * sizeof *l);
    for (char *p = strtok(t, "\n"); p; p = strtok(NULL, "\n")) { if (n == cap) l = realloc(l, (cap *= 2) * sizeof *l); l[n++] = p; }
    qsort(l, n, sizeof *l, cmpline);
    buf o = {0}; bput(&o, "", 0);
    for (size_t i = 0; i < n; i++) { bput(&o, l[i], strlen(l[i])); bput(&o, "\n", 1); }
    free(l); free(t); return o.s;
}
static char *asm_run(void *a, const char *sql, int *rc) {
    char tmpl[] = "/tmp/hdgl_asql_outXXXXXX";
    int fd = mkstemp(tmpl); unlink(tmpl);
    fflush(stdout); int save = dup(1); dup2(fd, 1);
    *rc = hz_sql(a, sql);
    dup2(save, 1); close(save);
    off_t n = lseek(fd, 0, SEEK_END); char *o = malloc((size_t)n + 1);
    if (pread(fd, o, (size_t)n, 0) != n) n = 0;
    o[n] = 0; close(fd); return o;
}

/* ---- random statements in the subset ---- */
static unsigned long rs = 1;
static unsigned rnd(void) { rs = rs * 6364136223846793005UL + 1442695040888963407UL; return (unsigned)(rs >> 33); }
static const char *TBL[4] = {
    "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER DEFAULT 7)",
    "CREATE TABLE posts (pid INTEGER PRIMARY KEY, uid INTEGER REFERENCES users(id), body TEXT)",
    "CREATE TABLE kv (k TEXT PRIMARY KEY, v TEXT DEFAULT 'none', n INTEGER)",
    "CREATE TABLE log (msg TEXT, n INTEGER)",
};
static const char *TN[4] = { "users", "posts", "kv", "log" };
static const char *COLS[4][3] = { { "id", "name", "age" }, { "pid", "uid", "body" }, { "k", "v", "n" }, { "msg", "n", NULL } };
static const int NC[4] = { 3, 3, 3, 2 };
static const int ISINT[4][3] = { { 1, 0, 1 }, { 1, 1, 0 }, { 0, 0, 1 }, { 0, 1, 0 } };
static const char *TXT[] = { "'ann'", "'bob'", "'it''s'", "''", "'x y z'", "'Zed'", "'5'", "'a|b'", "'07'", "'-3'",
    "'18446744073709551616'", "'-000123456789012345678901234567890'", "'99999999999999999999'" };

/* integers past 64 bits: kept exact (C: limbs, asm: the digits), the same bytes in the rows */
static char D1232[1240], D1233[1240], DOVER[1240], D300[320];
static const char *BIGI[] = { "9223372036854775807", "-9223372036854775808", "9223372036854775808", "-9223372036854775809",
    "18446744073709551616", "00000000000000000000000000012", "-0000000000000000000000340282366920938463463374607431768211456",
    "1234567890123456789", D300, D1232, D1233, DOVER, "-0000000000000000000000000000" };
#define NBIGI 13
static void big_init(void) {
    for (int i = 0; i < 1232; i++) D1232[i] = (char)('0' + (i * 7 + 3) % 10);
    D1232[0] = '8';
    D1233[0] = '1'; for (int i = 1; i < 1233; i++) D1233[i] = '0';      /* 10^1232 < 2^4095 */
    for (int i = 0; i < 1233; i++) DOVER[i] = '9';                      /* past 2^4095: refused / kept as text */
    D300[0] = '-'; for (int i = 1; i < 301; i++) D300[i] = (char)('1' + (i * 3) % 9);
}

static void lit(buf *b, int isint, int nullable) {
    char t[64]; unsigned r = rnd() % 20;
    if (nullable && r == 0) { bput(b, "NULL", 4); return; }
    if (isint && (r == 2 || r == 3)) { const char *s = BIGI[rnd() % NBIGI]; bput(b, s, strlen(s)); }
    else if (isint) { int v = (int)(rnd() % 12) - (r == 1 ? 20 : 0); snprintf(t, sizeof t, "%d", v); bput(b, t, strlen(t)); }
    else { const char *s = TXT[rnd() % 13]; bput(b, s, strlen(s)); }
}
static void gen(buf *b) {
    int t = (int)(rnd() % 4);
    unsigned r = rnd() % 100;
    char tmp[256];
    b->n = 0; bput(b, "", 0);
    if (r < 40) {                                   /* INSERT */
        const char *conf[4] = { "", "OR REPLACE ", "OR IGNORE ", "" };
        snprintf(tmp, sizeof tmp, "INSERT %sINTO %s", conf[rnd() % 4], TN[t]); bput(b, tmp, strlen(tmp));
        int cols = rnd() % 3 == 0;                  /* a column list: the last columns left out */
        int nc = NC[t];
        if (cols) { nc = 1 + (int)(rnd() % (unsigned)NC[t]); bput(b, " (", 2);
            for (int i = 0; i < nc; i++) { if (i) bput(b, ", ", 2); bput(b, COLS[t][i], strlen(COLS[t][i])); } bput(b, ")", 1); }
        bput(b, " VALUES ", 8);
        int rows = 1 + (rnd() % 4 == 0 ? (int)(rnd() % 4) : 0);
        for (int k = 0; k < rows; k++) {
            if (k) bput(b, ", ", 2);
            bput(b, "(", 1);
            for (int i = 0; i < nc; i++) { if (i) bput(b, ", ", 2); lit(b, ISINT[t][i], 1); }
            bput(b, ")", 1);
        }
    } else if (r < 65) {                            /* SELECT */
        unsigned f = rnd() % 3;
        if (f == 0) snprintf(tmp, sizeof tmp, "SELECT * FROM %s", TN[t]);
        else if (f == 1) snprintf(tmp, sizeof tmp, "SELECT COUNT(*) FROM %s", TN[t]);
        else snprintf(tmp, sizeof tmp, "SELECT %s, %s FROM %s", COLS[t][NC[t] - 1], COLS[t][0], TN[t]);
        bput(b, tmp, strlen(tmp));
        if (rnd() % 2) { int c = (int)(rnd() % (unsigned)NC[t]); snprintf(tmp, sizeof tmp, " WHERE %s = ", COLS[t][c]); bput(b, tmp, strlen(tmp)); lit(b, ISINT[t][c], 0); }
    } else if (r < 80) {                            /* UPDATE (never the key) */
        int c = 1 + (int)(rnd() % (unsigned)(NC[t] - 1));
        if (t == 3) c = (int)(rnd() % 2);
        snprintf(tmp, sizeof tmp, "UPDATE %s SET %s = ", TN[t], COLS[t][c]); bput(b, tmp, strlen(tmp)); lit(b, ISINT[t][c], c != 1 || t != 0);
        if (rnd() % 4) { int w = (int)(rnd() % (unsigned)NC[t]); snprintf(tmp, sizeof tmp, " WHERE %s = ", COLS[t][w]); bput(b, tmp, strlen(tmp)); lit(b, ISINT[t][w], 0); }
    } else if (r < 92) {                            /* DELETE */
        snprintf(tmp, sizeof tmp, "DELETE FROM %s", TN[t]); bput(b, tmp, strlen(tmp));
        if (rnd() % 6) { int w = (int)(rnd() % (unsigned)NC[t]); snprintf(tmp, sizeof tmp, " WHERE %s = ", COLS[t][w]); bput(b, tmp, strlen(tmp)); lit(b, ISINT[t][w], 0); }
    } else if (r < 96) {                            /* DROP and CREATE again */
        snprintf(tmp, sizeof tmp, "DROP TABLE %s%s", rnd() % 2 ? "IF EXISTS " : "", TN[t]); bput(b, tmp, strlen(tmp));
    } else {
        snprintf(tmp, sizeof tmp, "CREATE TABLE %s%s", rnd() % 2 ? "IF NOT EXISTS " : "", TBL[t] + 13); bput(b, tmp, strlen(tmp));
    }
}

/* one statement through both; the same answer, or the same failure */
static void both(hdgl_db *c, void *a, const char *q, int seed) {
    buf co = {0}; bput(&co, "", 0);
    char *err = NULL; int arc;
    int crc = hdgl_exec(c, q, c_row, &co, &err);
    char *ao = asm_run(a, q, &arc);
    int aerr = !strncmp(ao, "Error:", 6);
    CHECK((crc != HDGL_OK) == aerr, "seed %d bulk: [%.80s] C %s / asm %s", seed, q, crc == HDGL_OK ? "ok" : err, aerr ? ao : "ok");
    if (crc == HDGL_OK && !aerr) {
        char *x = sorted(co.s), *y = sorted(ao);
        CHECK(!strcmp(x, y), "seed %d bulk: [%.80s] answers differ (%zu vs %zu bytes)", seed, q, strlen(x), strlen(y));
        free(x); free(y);
    }
    hdgl_free(err); free(co.s); free(ao);
}
/* big volumes: more changes than the asm change log holds, mostly dead
 * snapshots, a row that moves to another table */
static void bulk(hdgl_db *c, void *a, int seed) {
    char q[8192];
    both(c, a, "CREATE TABLE IF NOT EXISTS log (msg TEXT, n INTEGER)", seed);
    both(c, a, "CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT DEFAULT 'none', n INTEGER)", seed);
    both(c, a, "SELECT COUNT(*) FROM log WHERE n = 3", seed);        /* a snapshot, then 70,000 changes */
    for (int st = 0; st < 700; st++) {
        int l = snprintf(q, sizeof q, "INSERT INTO log VALUES ");
        for (int r = 0; r < 100; r++) l += snprintf(q + l, sizeof q - (size_t)l, "%s('m%d', %d)", r ? ", " : "", st * 100 + r, (st * 100 + r) % 12);
        both(c, a, q, seed);
    }
    both(c, a, "SELECT COUNT(*) FROM log WHERE n = 3", seed);
    both(c, a, "SELECT * FROM log WHERE n = 11", seed);
    for (int n = 0; n < 8; n++) { snprintf(q, sizeof q, "DELETE FROM log WHERE n = %d", n); both(c, a, q, seed); }
    both(c, a, "SELECT COUNT(*) FROM log", seed);                    /* two thirds dead: packed again */
    both(c, a, "INSERT INTO log VALUES ('after', 1)", seed);
    both(c, a, "SELECT * FROM log WHERE msg = 'after'", seed);
    both(c, a, "UPDATE log SET msg = 'nine' WHERE n = 9", seed);
    both(c, a, "SELECT COUNT(*) FROM log WHERE msg = 'nine'", seed);
    both(c, a, "SELECT COUNT(*) FROM kv", seed);
    /* a record moves to another table (raw put), then back */
    zchg_store_t *cs = hdgl_store(c);
    const char *mj = "{\"k\":\"moved\",\"v\":\"x\",\"n\":1}";
    int r1 = zchg_store_put(cs, "log/70005", "kv", NULL, mj, strlen(mj)), r2 = hz_put(a, "log/70005", "kv", NULL, mj, strlen(mj));
    CHECK(r1 == 0 && r2 == 0, "raw put %d %d", r1, r2);
    both(c, a, "SELECT COUNT(*) FROM log", seed);
    both(c, a, "SELECT * FROM kv", seed);
    const char *lj = "{\"msg\":\"back\",\"n\":10}";
    r1 = zchg_store_put(cs, "log/70005", "log", NULL, lj, strlen(lj)); r2 = hz_put(a, "log/70005", "log", NULL, lj, strlen(lj));
    both(c, a, "SELECT * FROM log WHERE n = 10", seed);
    both(c, a, "SELECT * FROM kv", seed);
}

/* every live record (key, table, parent, json) of one database, sorted */
static char *dump(const char *dir, uint32_t strands) {
    zchg_store_t s; buf o = {0}; bput(&o, "", 0);
    if (zchg_store_open_ex(&s, dir, SEC, strlen(SEC), strands, 0, 0, 1) != 0) return o.s;
    if (zchg_store_seal_state(&s) != 1) bput(&o, "BAD SEAL\n", 9);
    for (uint32_t i = 0; i < s.index_cap; i++) {
        zchg_store_record_t *r = s.index[i];
        if (!r || r->deleted || !r->key) continue;
        zchg_store_touch(&s, r);                                 /* v0.6: a body in S- comes back */
        bput(&o, r->key, strlen(r->key)); bput(&o, "\t", 1);
        bput(&o, r->record_type, strlen(r->record_type)); bput(&o, "\t", 1);
        bput(&o, r->lattice_ref, strlen(r->lattice_ref)); bput(&o, "\t", 1);
        bput(&o, r->payload, r->payload_len); bput(&o, "\n", 1);
    }
    zchg_store_close(&s);
    char *x = sorted(o.s); free(o.s); return x;
}

int main(int argc, char **argv) {
    setenv("HDGL_QUIET", "1", 1);
    int seeds = argc > 1 ? atoi(argv[1]) : 5, nops = argc > 2 ? atoi(argv[2]) : 600;
    verbose = getenv("V") ? atoi(getenv("V")) : 0;
    int same_files = 0, seeds_run = 0;
    for (int seed = getenv("SEED") ? atoi(getenv("SEED")) : 1; seed <= seeds; seed++) {
        rs = (unsigned long)seed * 2654435761UL;
        big_init();
        uint32_t strands = (seed % 3 == 0) ? 16 : 8;
        wipe(DC); wipe(DA);
        hz_clock_ms = fixed_ms;
        hdgl_db *c = NULL;
        CHECK(hdgl_open_ex(DC, SEC, strands, &c) == HDGL_OK, "C open");
        void *a = hz_open(DA, SEC, strlen(SEC), strands);
        CHECK(a && hz_state(a) == 1, "asm open");
        if (!c || !a) break;
        for (int t = 0; t < 4; t++) {
            char *e = NULL; int rc; free(asm_run(a, TBL[t], &rc));
            CHECK(hdgl_exec(c, TBL[t], NULL, NULL, &e) == HDGL_OK, "C create %s", e ? e : ""); hdgl_free(e);
        }
        buf q = {0}; int inbatch = 0;
        for (int i = 0; i < nops; i++) {
            if (rnd() % 9 == 0) fixed_ms++;
            hz_clock_ms = fixed_ms;
            if (rnd() % 40 == 0) { gen(&q); q.n = 0; bput(&q, inbatch ? "COMMIT" : "BEGIN", inbatch ? 6 : 5); inbatch = !inbatch; }
            else gen(&q);
            buf co = {0}; bput(&co, "", 0);
            char *err = NULL;
            if (verbose > 1) fprintf(stderr, "> %s\n", q.s);
            int crc = hdgl_exec(c, q.s, c_row, &co, &err);
            int arc; char *ao = asm_run(a, q.s, &arc);
            int aerr = !strncmp(ao, "Error:", 6);
            CHECK((crc != HDGL_OK) == aerr, "seed %d op %d: [%s] C %s / asm %s", seed, i, q.s, crc == HDGL_OK ? "ok" : err, aerr ? ao : "ok");
            if (crc == HDGL_OK && !aerr) {
                char *x = sorted(co.s), *y = sorted(ao);
                CHECK(!strcmp(x, y), "seed %d op %d: [%s]\n--- C\n%s--- asm\n%s", seed, i, q.s, x, y);
                free(x); free(y);
            }
            if (verbose) fprintf(stderr, "%s -> %s%s", q.s, crc == HDGL_OK ? "ok\n" : "error\n", aerr ? ao : "");
            hdgl_free(err); free(co.s); free(ao);
            if (getenv("BYTES") || i % 50 == 49) {   /* same bytes on disk, statement by statement */
                char cmd[512]; snprintf(cmd, sizeof cmd, "diff -rq -x snap.hdgl %s %s >/dev/null 2>&1", DC, DA);
                int same = system(cmd) == 0;
                CHECK(same, "seed %d: files differ after op %d: %s", seed, i, q.s);
                if (!same && getenv("BYTES")) exit(2);
            }
        }
        if (inbatch) { char *e = NULL; int rc; hdgl_exec(c, "COMMIT", NULL, NULL, &e); hdgl_free(e); free(asm_run(a, "COMMIT", &rc)); }
        if (seed % 6 == 1) bulk(c, a, seed);
        hdgl_close(c); hz_close(a);
        char *dc = dump(DC, strands), *da = dump(DA, strands);
        CHECK(!strcmp(dc, da) && !strstr(dc, "BAD SEAL"), "seed %d: the two databases hold different rows", seed);
        if (strcmp(dc, da)) { FILE *f = fopen("/tmp/asql_c.txt", "w"); fputs(dc, f); fclose(f); f = fopen("/tmp/asql_a.txt", "w"); fputs(da, f); fclose(f); }
        free(dc); free(da);
        /* each opens the other's: asm reads the C database, C the asm one */
        void *x = hz_open(DC, SEC, strlen(SEC), strands);
        CHECK(x && hz_state(x) == 1, "seed %d: asm opens the C database", seed);
        int rc; char *o1 = x ? asm_run(x, "SELECT COUNT(*) FROM users; SELECT * FROM kv", &rc) : strdup("");
        if (x) hz_close(x);
        hdgl_db *y = NULL;
        CHECK(hdgl_open_ex(DA, SEC, strands, &y) == HDGL_OK, "seed %d: C opens the asm database", seed);
        buf o2 = {0}; bput(&o2, "", 0); char *e = NULL;
        if (y) { hdgl_exec(y, "SELECT COUNT(*) FROM users; SELECT * FROM kv", c_row, &o2, &e); hdgl_free(e); hdgl_close(y); }
        char *s1 = sorted(o1), *s2 = sorted(o2.s);
        CHECK(!strcmp(s1, s2), "seed %d: cross-open reads differ\n%s---\n%s", seed, s1, s2);
        free(s1); free(s2); free(o1); free(o2.s); free(q.s);
        /* byte for byte at the end too (cross-open wrote nothing) */
        char cmd[512]; snprintf(cmd, sizeof cmd, "diff -rq -x snap.hdgl %s %s >/dev/null 2>&1", DC, DA);
        int same = system(cmd) == 0;
        CHECK(same, "seed %d: files differ at the end", seed);
        same_files += same;
        seeds_run++;
    }
    printf("asm SQL vs C: %d checks, %d failed; byte-identical files in %d of %d seeds\n", checks, fails, same_files, seeds_run);
    wipe(DC); wipe(DA);
    return fails ? 1 : 0;
}
