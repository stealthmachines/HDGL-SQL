/* test_asm_prep.c - prepared statements written in asm (hz_prepare / bind /
 * step / column, the sqlite3 shape) against the C prepared statements
 * (hdgl_prepare / bind / run) on the same random scripts. Values are written
 * in the SQL or bound to '?'; statements are kept and used again (reset and
 * bound afresh), as a binding would. Every statement must succeed or fail in
 * both, return the same rows, and the two databases must stay the same bytes
 * on disk. Ends with a key-lane speed check, one core. */
#define _GNU_SOURCE
#include "hdgl_sql.h"
#include "zchg_store.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void *hz_open(const char *dir, const char *secret, size_t slen, uint32_t strands);
void  hz_close(void *h);
int   hz_sql(void *h, const char *text);
int   hz_state(void *h);
void *hz_prepare(void *h, const char *sql);
int   hz_bind_int(void *st, int n, long long v);
int   hz_bind_text(void *st, int n, const char *s, size_t len);
int   hz_bind_null(void *st, int n);
int   hz_bind_count(void *st);
int   hz_step(void *st);
int   hz_reset(void *st);
void  hz_finalize(void *st);
long  hz_column_count(void *st);
const char *hz_column_name(void *st, int i, size_t *len);
int   hz_column_type(void *st, int i);
long long hz_column_int(void *st, int i);
const char *hz_column_text(void *st, int i, size_t *len);
const char *hz_errmsg(void *h);
extern uint64_t hz_clock_ms;

static uint64_t fixed_ms = 1765900000123ULL;
int __wrap_clock_gettime(clockid_t c, struct timespec *ts) {
    (void)c; ts->tv_sec = (time_t)(fixed_ms / 1000); ts->tv_nsec = (long)(fixed_ms % 1000) * 1000000L; return 0;
}
static int fails = 0, checks = 0, verbose = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const char *SEC = "asm-prep-secret";
static const char *DC = "/tmp/hdgl_aprep_c", *DA = "/tmp/hdgl_aprep_a";
static void wipe(const char *d) {
    DIR *dd = opendir(d); if (!dd) return;
    struct dirent *e; char p[4096];
    while ((e = readdir(dd))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    closedir(dd); rmdir(d);
}
typedef struct { char *s; size_t n, cap; } buf;
static void bput(buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->s = realloc(b->s, b->cap); }
    memcpy(b->s + b->n, s, n); b->n += n; b->s[b->n] = 0;
}
static int c_row(void *u, int nc, char **v, char **names) {
    (void)names; buf *b = u;
    for (int i = 0; i < nc; i++) { if (i) bput(b, "|", 1); if (v[i]) bput(b, v[i], strlen(v[i])); else bput(b, "\x01", 1); }
    bput(b, "\n", 1);
    return 0;
}
static int cmpline(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static char *sorted(const char *s) {
    char *t = strdup(s ? s : ""); size_t n = 0, cap = 16; char **l = malloc(cap * sizeof *l);
    for (char *p = strtok(t, "\n"); p; p = strtok(NULL, "\n")) { if (n == cap) l = realloc(l, (cap *= 2) * sizeof *l); l[n++] = p; }
    qsort(l, n, sizeof *l, cmpline);
    buf o = {0}; bput(&o, "", 0);
    for (size_t i = 0; i < n; i++) { bput(&o, l[i], strlen(l[i])); bput(&o, "\n", 1); }
    free(l); free(t); return o.s;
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
static const char *TXT[] = { "'ann'", "'bob'", "'it''s'", "''", "'x y z'", "'t\tb\x01\n'", "'5'", "'a|b'", "'07'", "'-3'",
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

/* a value: written in the SQL, or a '?' with the value bound later */
typedef struct { int kind; long long i; char t[1300]; } par;   /* kind 0 null, 1 int, 2 text */
static par P[64]; static int np;
static void lit(buf *b, int isint, int nullable) {
    char t[64]; unsigned r = rnd() % 20;
    int asp = np < 64 && rnd() % 3 != 0;
    if (nullable && r == 0) { if (asp) { P[np++].kind = 0; bput(b, "?", 1); } else bput(b, "NULL", 4); return; }
    if (isint && (r == 2 || r == 3)) { const char *s = BIGI[rnd() % NBIGI];    /* bound as text: the INTEGER column takes it */
        if (asp) { snprintf(P[np].t, sizeof P[np].t, "%s", s); P[np++].kind = 2; bput(b, "?", 1); return; }
        bput(b, s, strlen(s)); return; }
    if (isint) { int v = (int)(rnd() % 12) - (r == 1 ? 20 : 0);
        if (asp) { P[np].kind = 1; P[np++].i = v; bput(b, "?", 1); return; }
        snprintf(t, sizeof t, "%d", v); bput(b, t, strlen(t)); }
    else { const char *s = TXT[rnd() % 13];
        if (asp) { /* the text without its quotes, '' made ' */
            size_t n = 0; for (const char *p = s + 1; p[1]; p++) { P[np].t[n++] = *p; if (*p == '\'' && p[1] == '\'') p++; }
            P[np].t[n] = 0; P[np++].kind = 2; bput(b, "?", 1); return; }
        bput(b, s, strlen(s)); }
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

/* kept statements, by SQL text, on each side */
#define KEEP 24
typedef struct { char *sql; hdgl_stmt *c; void *a; } kept;
static kept K[KEEP]; static int nk;
static kept *find(hdgl_db *c, void *a, const char *sql, char **cerr, int *aok) {
    for (int i = 0; i < nk; i++) if (!strcmp(K[i].sql, sql)) { *aok = 1; return &K[i]; }
    kept *k;
    if (nk < KEEP) k = &K[nk++];
    else { k = &K[rnd() % KEEP]; free(k->sql); hdgl_finalize(k->c); hz_finalize(k->a); }
    k->sql = strdup(sql); k->c = NULL;
    if (hdgl_prepare(c, sql, &k->c, cerr) != HDGL_OK) k->c = NULL;
    k->a = hz_prepare(a, sql); *aok = k->a != NULL;
    return k;
}
static void drop_all(void) { for (int i = 0; i < nk; i++) { free(K[i].sql); hdgl_finalize(K[i].c); hz_finalize(K[i].a); } nk = 0; }

/* the asm statement's rows, as the C callback writes them; also checks the
 * column calls agree with one another */
static int a_rows(void *st, buf *o, int seed, const char *q) {
    int rc;
    while ((rc = hz_step(st)) == 100) {
        long nc = hz_column_count(st);
        for (int i = 0; i < nc; i++) {
            size_t len = 0; int ty = hz_column_type(st, i);
            const char *t = hz_column_text(st, i, &len);
            if (i) bput(o, "|", 1);
            if (!t) { CHECK(ty == 5, "seed %d [%s]: NULL text but type %d", seed, q, ty); bput(o, "\x01", 1); continue; }
            CHECK(len == strlen(t), "seed %d [%s]: column %d length", seed, q, i);
            if (ty == 1) { char dg[24]; snprintf(dg, sizeof dg, "%lld", hz_column_int(st, i));
                CHECK(!strcmp(dg, t), "seed %d [%s]: column_int %s vs %s", seed, q, dg, t); }
            bput(o, t, len);
        }
        bput(o, "\n", 1);
    }
    return rc;
}

static void run_one(hdgl_db *c, void *a, const char *q, int seed, int op) {
    char *cerr = NULL; int aok;
    kept *k = find(c, a, q, &cerr, &aok);
    buf co = {0}, ao = {0}; bput(&co, "", 0); bput(&ao, "", 0);
    int crc = k->c ? HDGL_OK : HDGL_ERROR;
    if (k->c) {
        CHECK(hdgl_bind_count(k->c) == np && hz_bind_count(k->a) == np, "seed %d [%s]: %d params, C %d asm %d", seed, q, np, hdgl_bind_count(k->c), hz_bind_count(k->a));
        for (int i = 0; i < np; i++) {
            if (P[i].kind == 0) hdgl_bind_null(k->c, i + 1);
            else if (P[i].kind == 1) hdgl_bind_int(k->c, i + 1, P[i].i);
            else hdgl_bind_text(k->c, i + 1, P[i].t, -1);
        }
        crc = hdgl_run(k->c, c_row, &co, &cerr);
    }
    int arc = 1;
    if (aok) {
        hz_reset(k->a);
        for (int i = 0; i < np; i++) {
            if (P[i].kind == 0) hz_bind_null(k->a, i + 1);
            else if (P[i].kind == 1) hz_bind_int(k->a, i + 1, P[i].i);
            else hz_bind_text(k->a, i + 1, P[i].t, strlen(P[i].t));
        }
        arc = a_rows(k->a, &ao, seed, q);
    }
    int aerr = arc != 101;
    CHECK((crc != HDGL_OK) == aerr, "seed %d op %d: [%s] C %s / asm %s", seed, op, q, crc == HDGL_OK ? "ok" : (cerr ? cerr : "?"), aerr ? hz_errmsg(a) : "ok");
    if (crc == HDGL_OK && !aerr) {
        char *x = sorted(co.s), *y = sorted(ao.s);
        CHECK(!strcmp(x, y), "seed %d op %d: [%s]\n--- C\n%s--- asm\n%s", seed, op, q, x, y);
        free(x); free(y);
    }
    if (verbose) fprintf(stderr, "%s (%d params) -> %s / %s\n", q, np, crc == HDGL_OK ? "ok" : "error", aerr ? hz_errmsg(a) : "ok");
    hdgl_free(cerr); free(co.s); free(ao.s);
}

int __real_clock_gettime(clockid_t c, struct timespec *ts);
static double now(void) { struct timespec t; __real_clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* one-core key lane: SELECT ... WHERE id = ?, prepared once */
static void bench(void) {
    wipe(DC); wipe(DA);
    hdgl_db *c = NULL; hdgl_open(DC, SEC, &c);
    void *a = hz_open(DA, SEC, strlen(SEC), 8);
    const char *mk = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER)";
    hdgl_exec(c, mk, NULL, NULL, NULL); hz_sql(a, mk);
    hdgl_stmt *ci; hdgl_prepare(c, "INSERT INTO users VALUES (?, ?, ?)", &ci, NULL);
    void *ai = hz_prepare(a, "INSERT INTO users VALUES (?, ?, ?)");
    int N = 20000; char nm[32];
    hdgl_exec(c, "BEGIN", NULL, NULL, NULL); hz_sql(a, "BEGIN");
    double t0 = now();
    for (int i = 1; i <= N; i++) { snprintf(nm, sizeof nm, "user%d", i); hdgl_bind_int(ci, 1, i); hdgl_bind_text(ci, 2, nm, -1); hdgl_bind_int(ci, 3, i % 90); hdgl_run(ci, NULL, NULL, NULL); }
    double t1 = now();
    for (int i = 1; i <= N; i++) { int l = snprintf(nm, sizeof nm, "user%d", i); hz_reset(ai); hz_bind_int(ai, 1, i); hz_bind_text(ai, 2, nm, (size_t)l); hz_bind_int(ai, 3, i % 90); hz_step(ai); }
    double t2 = now();
    hdgl_exec(c, "COMMIT", NULL, NULL, NULL); hz_sql(a, "COMMIT");
    printf("prepared INSERT, %d rows: C %.2fM/s, asm %.2fM/s\n", N, N / (t1 - t0) / 1e6, N / (t2 - t1) / 1e6);
    hdgl_stmt *cs; hdgl_prepare(c, "SELECT name, age FROM users WHERE id = ?", &cs, NULL);
    void *as = hz_prepare(a, "SELECT name, age FROM users WHERE id = ?");
    int Q = getenv("BQ") ? atoi(getenv("BQ")) : 2000000; long long sum1 = 0, sum2 = 0;
    buf o = {0}; bput(&o, "", 0);
    t0 = now();
    for (int i = 0; i < Q; i++) { hdgl_bind_int(cs, 1, 1 + (int)(((long long)i * 7919) % N)); o.n = 0; hdgl_run(cs, c_row, &o, NULL); sum1 += (long long)o.n; }
    t1 = now();
    for (int i = 0; i < Q; i++) {
        hz_reset(as); hz_bind_int(as, 1, 1 + (int)(((long long)i * 7919) % N));
        while (hz_step(as) == 100) { size_t l1, l2; hz_column_text(as, 0, &l1); hz_column_text(as, 1, &l2); sum2 += (long long)(l1 + l2 + 2); }
    }
    t2 = now();
    CHECK(sum1 == sum2, "bench: the two read different bytes (%lld vs %lld)", sum1, sum2);
    printf("prepared key SELECT, %d lookups: C %.2fM/s, asm %.2fM/s\n", Q, Q / (t1 - t0) / 1e6, Q / (t2 - t1) / 1e6);
    hdgl_stmt *cu; hdgl_prepare(c, "UPDATE users SET age = ? WHERE id = ?", &cu, NULL);
    void *au = hz_prepare(a, "UPDATE users SET age = ? WHERE id = ?");
    int U = 200000;
    t0 = now();
    for (int i = 0; i < U; i++) { hdgl_bind_int(cu, 1, i % 77); hdgl_bind_int(cu, 2, 1 + (int)(((long long)i * 7919) % N)); hdgl_run(cu, NULL, NULL, NULL); }
    t1 = now();
    for (int i = 0; i < U; i++) { hz_reset(au); hz_bind_int(au, 1, i % 77); hz_bind_int(au, 2, 1 + (int)(((long long)i * 7919) % N)); hz_step(au); }
    t2 = now();
    printf("prepared key UPDATE, %d writes: C %.2fM/s, asm %.2fM/s\n", U, U / (t1 - t0) / 1e6, U / (t2 - t1) / 1e6);
    hdgl_finalize(ci); hdgl_finalize(cs); hdgl_finalize(cu); hz_finalize(ai); hz_finalize(as); hz_finalize(au);
    free(o.s); hdgl_close(c); hz_close(a);
    wipe(DC); wipe(DA);
}

/* cases the random scripts do not reach */
static void directed(void) {
    wipe(DC); wipe(DA);
    hdgl_db *c = NULL; hdgl_open(DC, SEC, &c);
    void *a = hz_open(DA, SEC, strlen(SEC), 8);
    nk = 0;
    np = 0; run_one(c, a, "CREATE TABLE t (id INTEGER PRIMARY KEY, s TEXT, n INTEGER)", 0, -1);
    /* awkward text, bound and read back */
    const char *odd[] = { "quote \" here", "back\\slash", "tab\there", "line\nbreak", "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80", "it's", "", "{\"json\":1}", "null", "12" };
    for (int i = 0; i < 10; i++) {
        np = 2; P[0].kind = 1; P[0].i = i + 1; P[1].kind = 2; strcpy(P[1].t, odd[i]);
        run_one(c, a, "INSERT INTO t (id, s) VALUES (?, ?)", 0, i);
    }
    void *st = hz_prepare(a, "SELECT s, n, s, id FROM t WHERE id = ?");
    for (int i = 0; i < 10; i++) {
        hz_reset(st); hz_bind_int(st, 1, i + 1);
        CHECK(hz_step(st) == 100, "directed: row %d", i + 1);
        size_t l0, l2, l3; const char *t0 = hz_column_text(st, 0, &l0), *t2 = hz_column_text(st, 2, &l2), *t3 = hz_column_text(st, 3, &l3);
        CHECK(t0 && !strcmp(t0, odd[i]) && l0 == strlen(odd[i]), "directed: text %d back as [%s]", i, t0 ? t0 : "(null)");
        CHECK(t2 && !strcmp(t2, odd[i]) && t0 && !strcmp(t0, odd[i]), "directed: two columns' text both kept (%d)", i);
        CHECK(hz_column_type(st, 0) == 3 && hz_column_type(st, 1) == 5 && hz_column_type(st, 3) == 1, "directed: types %d %d %d", hz_column_type(st, 0), hz_column_type(st, 1), hz_column_type(st, 3));
        CHECK(!hz_column_text(st, 1, NULL) && hz_column_int(st, 3) == i + 1 && t3 && atoi(t3) == i + 1, "directed: NULL and int (%d)", i);
        size_t nl; const char *nm = hz_column_name(st, 2, &nl);
        CHECK(nm && nl == 1 && nm[0] == 's', "directed: column name");
        CHECK(hz_step(st) == 101, "directed: one row only");
    }
    /* the key lane holds while other tables push its schema out of the cache */
    hz_reset(st); hz_bind_int(st, 1, 3); CHECK(hz_step(st) == 100, "directed: lane row");
    for (int t = 0; t < 40; t++) {
        char q[160]; snprintf(q, sizeof q, "CREATE TABLE x%d (k INTEGER PRIMARY KEY, v TEXT)", t); hz_sql(a, q);
        snprintf(q, sizeof q, "INSERT INTO x%d VALUES (3, 'from x%d')", t, t); hz_sql(a, q);
    }
    for (int r = 0; r < 3; r++)
        for (int t = 0; t < 40; t++) {
            char q[64]; snprintf(q, sizeof q, "SELECT COUNT(*) FROM x%d", t);
            int save = dup(1); FILE *nul = fopen("/dev/null", "w"); dup2(fileno(nul), 1); hz_sql(a, q); fflush(stdout); dup2(save, 1); close(save); fclose(nul);
            hz_reset(st); hz_bind_int(st, 1, 3);
            { int r1 = hz_step(st); const char *tx = r1 == 100 ? hz_column_text(st, 0, NULL) : NULL;
              CHECK(r1 == 100 && tx && !strcmp(tx, "tab\there") && hz_column_count(st) == 4, "directed: lane after cache reuse (x%d): step %d text [%s] ncol %ld err [%s]", t, r1, tx ? tx : "(null)", hz_column_count(st), hz_errmsg(a)); }
        }
    /* a statement on a dropped table errors; on a table made again, works */
    hz_sql(a, "DROP TABLE t");
    hz_reset(st); hz_bind_int(st, 1, 3);
    int rc = hz_step(st); CHECK(rc == 101 || rc == 1, "directed: dropped table, step %d", rc);
    hz_sql(a, "CREATE TABLE t (id INTEGER PRIMARY KEY, s TEXT, n INTEGER)"); hz_sql(a, "INSERT INTO t VALUES (3, 'again', 9)");
    hz_reset(st); hz_bind_int(st, 1, 3);
    CHECK(hz_step(st) == 100 && !strcmp(hz_column_text(st, 0, NULL), "again") && hz_column_int(st, 1) == 9, "directed: table made again");
    /* errors come back through hz_errmsg */
    void *bad = hz_prepare(a, "SELECT * FROM nosuch WHERE id = ?");
    hz_bind_int(bad, 1, 1); rc = hz_step(bad);
    CHECK(rc == 101 || (rc == 1 && hz_errmsg(a)[0]), "directed: missing table %d [%s]", rc, hz_errmsg(a));
    void *bad2 = hz_prepare(a, "INSERT INTO t VALUES (?, ?, ?)");
    hz_bind_int(bad2, 1, 3); rc = hz_step(bad2);
    CHECK(rc == 1 && strstr(hz_errmsg(a), "UNIQUE"), "directed: duplicate key %d [%s]", rc, hz_errmsg(a));
    CHECK(hz_bind_int(bad2, 4, 1) == 25 && hz_bind_int(bad2, 0, 1) == 25, "directed: bind out of range");
    CHECK(hz_bind_count(bad2) == 3, "directed: bind count");
    hz_finalize(bad); hz_finalize(bad2); hz_finalize(st);
    drop_all(); hdgl_close(c); hz_close(a);
    wipe(DC); wipe(DA);
}

int main(int argc, char **argv) {
    setenv("HDGL_QUIET", "1", 1);
    int seeds = argc > 1 ? atoi(argv[1]) : 5, nops = argc > 2 ? atoi(argv[2]) : 600;
    verbose = getenv("V") ? atoi(getenv("V")) : 0;
    if (getenv("BENCH")) { bench(); return fails ? 1 : 0; }
    int same_files = 0, seeds_run = 0;
    directed();
    for (int seed = getenv("SEED") ? atoi(getenv("SEED")) : 1; seed <= seeds; seed++) {
        rs = (unsigned long)seed * 2654435761UL + 17;
        big_init();
        uint32_t strands = (seed % 3 == 0) ? 16 : 8;
        wipe(DC); wipe(DA);
        hz_clock_ms = fixed_ms;
        hdgl_db *c = NULL;
        CHECK(hdgl_open_ex(DC, SEC, strands, &c) == HDGL_OK, "C open");
        void *a = hz_open(DA, SEC, strlen(SEC), strands);
        CHECK(a && hz_state(a) == 1, "asm open");
        if (!c || !a) break;
        for (int t = 0; t < 4; t++) { np = 0; run_one(c, a, TBL[t], seed, -1); }
        buf q = {0}; int inbatch = 0;
        for (int i = 0; i < nops; i++) {
            if (rnd() % 9 == 0) fixed_ms++;
            hz_clock_ms = fixed_ms;
            np = 0;
            if (rnd() % 40 == 0) { gen(&q); np = 0; q.n = 0; bput(&q, inbatch ? "COMMIT" : "BEGIN", inbatch ? 6 : 5); inbatch = !inbatch; }
            else gen(&q);
            run_one(c, a, q.s, seed, i);
            if (getenv("BYTES") || i % 50 == 49) {
                char cmd[512]; snprintf(cmd, sizeof cmd, "diff -rq -x snap.hdgl %s %s >/dev/null 2>&1", DC, DA);
                int same = system(cmd) == 0;
                CHECK(same, "seed %d: files differ after op %d: %s", seed, i, q.s);
                if (!same && getenv("BYTES")) exit(2);
            }
        }
        if (inbatch) { np = 0; run_one(c, a, "COMMIT", seed, nops); }
        drop_all();
        hdgl_close(c); hz_close(a);
        char cmd[512]; snprintf(cmd, sizeof cmd, "diff -rq -x snap.hdgl %s %s >/dev/null 2>&1", DC, DA);
        int same = system(cmd) == 0;
        CHECK(same, "seed %d: files differ at the end", seed);
        same_files += same; seeds_run++;
        free(q.s);
    }
    printf("asm prepared vs C prepared: %d checks, %d failed; byte-identical files in %d of %d seeds\n", checks, fails, same_files, seeds_run);
    wipe(DC); wipe(DA);
    return fails ? 1 : 0;
}
