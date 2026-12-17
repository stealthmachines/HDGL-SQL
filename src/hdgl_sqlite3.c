/*
 * hdgl_sqlite3.c  -  the sqlite3 C API, served by HDGL-SQL
 *
 * Built as libhdgl_sqlite3 and installed under the sqlite3 library name
 * (libsqlite3.so.0, sqlite3.dll), it lets programs and language bindings made
 * for sqlite3 run on the HDGL strand store unchanged: Python's sqlite3 module,
 * and any binding that links the system sqlite3 library.
 *
 * A "filename" is an HDGL-SQL directory (made if missing and the open asks to
 * create). ":memory:" is a fresh directory under the temp folder, removed at
 * close. The store's key: "?key=..." in a file: URI, else $HDGL_KEY, else
 * "hdgl-sql". Statements run through hdgl_prepare / hdgl_step; ":name",
 * "@name" and "$name" parameters are numbered here. User functions,
 * collations, BLOBs, backups, extensions and authorizers are refused with an
 * error code, never silently ignored.
 */
#if !defined(_WIN32)
#define _GNU_SOURCE
#endif
#include "sqlite3.h"
#include "hdgl_sql.h"
#include "zchg_store.h"
#include <ctype.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#if defined(_WIN32)
# include <windows.h>
# include <io.h>
# include <direct.h>
#else
# include <dirent.h>
# include <strings.h>
# include <unistd.h>
#endif

struct sqlite3 {
    hdgl_db *h;
    char *path;
    int tmp, ro;
    int err, xerr;
    char *msg;
    int nstmt, closing;
    sqlite3_stmt *stmts;
    unsigned tmask;
    int (*tcb)(unsigned, void *, void *, void *);
    void *tctx;
    int changes_dml;
    int ext_on;         /* sqlite3_extended_result_codes: return extended codes */
    char *fname;        /* path \0 key \0 value \0 ... \0 \0 (sqlite3_db_filename, sqlite3_uri_*) */
    struct ufn *ufns;   /* functions registered through the sqlite3 API */
    int (*commit_cb)(void *); void *commit_arg;
    void (*rollback_cb)(void *); void *rollback_arg;
    void (*update_cb)(void *, int, const char *, const char *, sqlite3_int64); void *update_arg;
    void (*wal_cb)(void); void *wal_arg;
    void (*trace_cb)(void *, const char *); void *trace_arg;
    void (*prof_cb)(void *, const char *, sqlite3_uint64); void *prof_arg;
    int fk;             /* PRAGMA foreign_keys */
    struct pset { char *name, *val; struct pset *next; } *psets;   /* other PRAGMA settings, echoed back */
    struct cdata { char *name; void *p; void (*d)(void *); struct cdata *next; } *cdata;
    void *err16;
};

struct sqlite3_stmt {
    sqlite3 *db;
    hdgl_stmt *h;
    char *sql;          /* the statement's own text (as given) */
    char **pname;       /* per parameter: ":name" or NULL */
    int npar;
    int last;           /* last step: SQLITE_ROW / SQLITE_DONE / an error */
    int kind;           /* 0 read, 1 write, 2 BEGIN/COMMIT/ROLLBACK */
    sqlite3_stmt *next;
    struct crs *cr;     /* a statement answered here (PRAGMA): its rows */
    sqlite3_value *cv; int ncv;      /* sqlite3_column_value, this row */
    void **tmp; int ntmp, ctmp;      /* this row's UTF-16 copies */
    void **keep; int nkeep, ckeep;   /* the statement's own copies (names) */
    int explain;
    sqlite3_uint64 t0;
};

struct sqlite3_value { int t; sqlite3_int64 i; double r; char *s; int n; int owns; void *u16; int frombind; };
struct crs { int ncol, nrows, cap, pos; char **names; struct sqlite3_value *cells; };

/* ---------------------------------------------------------------- library */

const char *sqlite3_libversion(void) { return SQLITE_VERSION; }
int sqlite3_libversion_number(void) { return SQLITE_VERSION_NUMBER; }
const char *sqlite3_sourceid(void) { return SQLITE_SOURCE_ID; }
int sqlite3_threadsafe(void) { return 2; }          /* one connection per thread */
int sqlite3_initialize(void) { return SQLITE_OK; }
int sqlite3_shutdown(void) { return SQLITE_OK; }
void *sqlite3_malloc(int n) { return n > 0 ? malloc((size_t)n) : NULL; }
void *sqlite3_malloc64(sqlite3_uint64 n) { return n ? malloc((size_t)n) : NULL; }
void *sqlite3_realloc(void *p, int n) { if (n <= 0) { free(p); return NULL; } return realloc(p, (size_t)n); }
void *sqlite3_realloc64(void *p, sqlite3_uint64 n) { if (!n) { free(p); return NULL; } return realloc(p, (size_t)n); }
void sqlite3_free(void *p) { free(p); }
int sqlite3_sleep(int ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL);
#endif
    return ms;
}
int sqlite3_stricmp(const char *a, const char *b) {
    for (;; a++, b++) { int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b); if (x != y || !x) return x - y; }
}
int sqlite3_strnicmp(const char *a, const char *b, int n) {
    for (; n > 0; n--, a++, b++) { int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b); if (x != y || !x) return x - y; }
    return 0;
}

const char *sqlite3_errstr(int rc) {
    switch (rc & 0xff) {
    case SQLITE_OK: return "not an error";
    case SQLITE_ERROR: return "SQL logic error";
    case SQLITE_INTERNAL: return "internal error";
    case SQLITE_PERM: return "access permission denied";
    case SQLITE_ABORT: return "query aborted";
    case SQLITE_BUSY: return "database is locked";
    case SQLITE_LOCKED: return "database table is locked";
    case SQLITE_NOMEM: return "out of memory";
    case SQLITE_READONLY: return "attempt to write a readonly database";
    case SQLITE_INTERRUPT: return "interrupted";
    case SQLITE_IOERR: return "disk I/O error";
    case SQLITE_CORRUPT: return "database disk image is malformed";
    case SQLITE_NOTFOUND: return "unknown operation";
    case SQLITE_FULL: return "database or disk is full";
    case SQLITE_CANTOPEN: return "unable to open database file";
    case SQLITE_PROTOCOL: return "locking protocol";
    case SQLITE_SCHEMA: return "database schema has changed";
    case SQLITE_TOOBIG: return "string or blob too big";
    case SQLITE_CONSTRAINT: return "constraint failed";
    case SQLITE_MISMATCH: return "datatype mismatch";
    case SQLITE_MISUSE: return "bad parameter or other API misuse";
    case SQLITE_AUTH: return "authorization denied";
    case SQLITE_RANGE: return "column index out of range";
    case SQLITE_NOTADB: return "file is not a database";
    case SQLITE_ROW: return "another row available";
    case SQLITE_DONE: return "no more rows available";
    default: return "unknown error";
    }
}

static char *dupn(const char *s, size_t n) { char *p = (char *)malloc(n + 1); if (!p) return NULL; memcpy(p, s, n); p[n] = 0; return p; }
static char *dups(const char *s) { return dupn(s, strlen(s)); }

static int set_err(sqlite3 *db, int xcode, const char *msg) {
    if (!db) return xcode & 0xff;
    db->xerr = xcode; db->err = xcode & 0xff;
    free(db->msg); db->msg = msg ? dups(msg) : NULL;
    return db->ext_on ? db->xerr : db->err;
}
static int ok(sqlite3 *db) { return set_err(db, SQLITE_OK, NULL); }

/* the result code an HDGL-SQL error message stands for */
static int code_of(const char *m) {
    if (!m) return SQLITE_ERROR;
    if (strstr(m, "UNIQUE constraint failed")) return SQLITE_CONSTRAINT_UNIQUE;
    if (strstr(m, "NOT NULL constraint failed")) return SQLITE_CONSTRAINT_NOTNULL;
    if (strstr(m, "FOREIGN KEY")) return SQLITE_CONSTRAINT_FOREIGNKEY;
    if (strstr(m, "constraint failed")) return SQLITE_CONSTRAINT;
    if (strstr(m, "datatype mismatch")) return SQLITE_MISMATCH;
    if (strstr(m, "store write failed")) return SQLITE_IOERR;
    return SQLITE_ERROR;
}

/* ------------------------------------------------------------ SQL scanning */

/* past whitespace and comments */
static const char *skip_ws(const char *p, const char *e) {
    for (;;) {
        while (p < e && isspace((unsigned char)*p)) p++;
        if (p + 1 < e && p[0] == '-' && p[1] == '-') { while (p < e && *p != '\n') p++; continue; }
        if (p + 1 < e && p[0] == '/' && p[1] == '*') {
            p += 2; while (p + 1 < e && !(p[0] == '*' && p[1] == '/')) p++;
            p = p + 1 < e ? p + 2 : e; continue;
        }
        return p;
    }
}
/* the end of the statement starting at p: its ';' (or e) */
static const char *stmt_end(const char *p, const char *e) {
    while (p < e) {
        char c = *p;
        if (c == '\'' || c == '"' || c == '`') {
            p++; while (p < e) { if (*p == c) { if (p + 1 < e && p[1] == c) { p += 2; continue; } break; } p++; }
            if (p < e) p++;
            continue;
        }
        if (c == '[') { while (p < e && *p != ']') p++; if (p < e) p++; continue; }
        if (c == '-' && p + 1 < e && p[1] == '-') { while (p < e && *p != '\n') p++; continue; }
        if (c == '/' && p + 1 < e && p[1] == '*') { p += 2; while (p + 1 < e && !(p[0] == '*' && p[1] == '/')) p++; p = p + 1 < e ? p + 2 : e; continue; }
        if (c == ';') return p;
        p++;
    }
    return e;
}

int sqlite3_complete(const char *sql) {
    const char *e = sql + strlen(sql), *p = sql;
    int any = 0;
    for (;;) {
        p = skip_ws(p, e);
        if (p >= e) return any;
        const char *q = stmt_end(p, e);
        if (q >= e) return 0;
        any = 1; p = q + 1;
    }
}

/* ":name" "@name" "$name" and "?" become "?N", numbered as sqlite3 numbers them */
typedef struct { char *s; size_t n, cap; } sb;
static void sbput(sb *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2 + 64; b->s = (char *)realloc(b->s, b->cap); if (!b->s) abort(); }
    memcpy(b->s + b->n, s, n); b->n += n; b->s[b->n] = 0;
}
static char *number_params(const char *p, const char *e, char ***names, int *npar) {
    sb o = {0}; sbput(&o, "", 0);
    char **nm = NULL; int cap = 0, mx = 0;
    while (p < e) {
        char c = *p;
        if (c == '\'' || c == '"' || c == '`' || c == '[') {
            const char *q = p; char cl = c == '[' ? ']' : c;
            q++; while (q < e) { if (*q == cl) { if (cl != ']' && q + 1 < e && q[1] == cl) { q += 2; continue; } break; } q++; }
            if (q < e) q++;
            sbput(&o, p, (size_t)(q - p)); p = q; continue;
        }
        if (c == '-' && p + 1 < e && p[1] == '-') { const char *q = p; while (q < e && *q != '\n') q++; sbput(&o, " ", 1); p = q; continue; }
        if (c == '/' && p + 1 < e && p[1] == '*') { const char *q = p + 2; while (q + 1 < e && !(q[0] == '*' && q[1] == '/')) q++; q = q + 1 < e ? q + 2 : e; sbput(&o, " ", 1); p = q; continue; }
        int idx = 0;
        if (c == '?') {
            const char *q = p + 1; long v = 0;
            while (q < e && isdigit((unsigned char)*q)) { v = v * 10 + (*q - '0'); q++; }
            idx = q > p + 1 ? (int)v : mx + 1;
            p = q;
        } else if ((c == ':' || c == '@' || c == '$') && p + 1 < e && (isalnum((unsigned char)p[1]) || p[1] == '_')) {
            const char *q = p + 1; while (q < e && (isalnum((unsigned char)*q) || *q == '_')) q++;
            size_t l = (size_t)(q - p);
            for (int i = 0; i < mx && !idx; i++) if (nm[i] && strlen(nm[i]) == l && !memcmp(nm[i], p, l)) idx = i + 1;
            if (!idx) {
                idx = mx + 1;
                if (idx > cap) { cap = idx * 2 + 8; nm = (char **)realloc(nm, sizeof(char *) * (size_t)cap); if (!nm) abort(); }
                for (int i = mx; i < cap; i++) nm[i] = NULL;
                nm[idx - 1] = dupn(p, l);
            }
            p = q;
        } else { sbput(&o, p, 1); p++; continue; }
        if (idx > mx) {
            if (idx > cap) { int oc = cap; cap = idx * 2 + 8; nm = (char **)realloc(nm, sizeof(char *) * (size_t)cap); if (!nm) abort(); for (int i = oc; i < cap; i++) nm[i] = NULL; }
            mx = idx;
        }
        char t[24]; int l = snprintf(t, sizeof t, "?%d", idx); sbput(&o, t, (size_t)l);
    }
    *names = nm; *npar = mx;
    return o.s;
}

static int kind_of(const char *p, const char *e) {
    p = skip_ws(p, e);
    const char *q = p; while (q < e && isalpha((unsigned char)*q)) q++;
    size_t l = (size_t)(q - p);
#define KW(w) (l == sizeof(w) - 1 && !sqlite3_strnicmp(p, w, (int)l))
    if (KW("SELECT") || KW("WITH") || KW("VALUES") || KW("EXPLAIN") || KW("PRAGMA") || KW("HISTORY")) return 0;
    if (KW("BEGIN") || KW("COMMIT") || KW("END") || KW("ROLLBACK") || KW("SAVEPOINT") || KW("RELEASE")) return 2;
    return 1;
#undef KW
}

/* ------------------------------------------------------------ connections */

static int is_dir(const char *p) { struct stat s; return stat(p, &s) == 0 && (s.st_mode & S_IFMT) == S_IFDIR; }
static int exists(const char *p) { struct stat s; return stat(p, &s) == 0; }

static char *temp_dir(void) {
#if defined(_WIN32)
    char base[MAX_PATH + 1]; DWORD n = GetTempPathA(sizeof base, base);
    if (!n) return NULL;
    char path[MAX_PATH + 64];
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "%shdgl-mem-%lu-%d", base, (unsigned long)GetCurrentProcessId(), (int)(GetTickCount() + (DWORD)i));
        if (_mkdir(path) == 0) return dups(path);
    }
    return NULL;
#else
    const char *b = getenv("TMPDIR"); if (!b || !*b) b = "/tmp";
    char path[4096]; snprintf(path, sizeof path, "%s/hdgl-mem-XXXXXX", b);
    if (!mkdtemp(path)) return NULL;
    return dups(path);
#endif
}
static void remove_dir(const char *d) {
#if defined(_WIN32)
    char pat[MAX_PATH + 8]; snprintf(pat, sizeof pat, "%s\\*", d);
    WIN32_FIND_DATAA f; HANDLE h = FindFirstFileA(pat, &f);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (f.cFileName[0] == '.') continue; char p[MAX_PATH * 2]; snprintf(p, sizeof p, "%s\\%s", d, f.cFileName); DeleteFileA(p); } while (FindNextFileA(h, &f));
        FindClose(h);
    }
    RemoveDirectoryA(d);
#else
    DIR *dd = opendir(d); if (!dd) return;
    struct dirent *e; char p[4096];
    while ((e = readdir(dd))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    closedir(dd); rmdir(d);
#endif
}
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1; }
static char *pct_decode(const char *s, size_t n) {
    char *o = (char *)malloc(n + 1), *w = o;
    if (!o) return NULL;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) { *w++ = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2])); i += 2; }
        else *w++ = s[i];
    }
    *w = 0; return o;
}

int sqlite3_open_v2(const char *filename, sqlite3 **out, int flags, const char *vfs) {
    (void)vfs;
    if (!out) return SQLITE_MISUSE;
    sqlite3 *db = (sqlite3 *)calloc(1, sizeof *db);
    *out = db;
    if (!db) return SQLITE_NOMEM;
    if (!(flags & (SQLITE_OPEN_READONLY | SQLITE_OPEN_READWRITE))) flags |= SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    char *path = NULL, *key = NULL;
    sb prm = {0}; sbput(&prm, "", 0);              /* URI parameters, as "k\0v\0" pairs */
    int mem = (flags & SQLITE_OPEN_MEMORY) != 0;
    const char *fn = filename ? filename : "";
    if (!strncmp(fn, "file:", 5)) {               /* a URI: file:path?key=..&mode=.. */
        const char *p = fn + 5, *q = strchr(p, '?'), *e = q ? q : p + strlen(p);
        if (p[0] == '/' && p[1] == '/') { p += 2; const char *sl = strchr(p, '/'); p = sl && sl < e ? sl : e; }
        path = pct_decode(p, (size_t)(e - p));
        while (q && *q) {
            q++;
            const char *amp = strchr(q, '&'), *end = amp ? amp : q + strlen(q), *eq = memchr(q, '=', (size_t)(end - q));
            if (eq) {
                size_t kl = (size_t)(eq - q);
                char *v = pct_decode(eq + 1, (size_t)(end - eq - 1));
                if (v) { sbput(&prm, q, kl); sbput(&prm, "", 1); sbput(&prm, v, strlen(v)); sbput(&prm, "", 1); }
                if (kl == 3 && !memcmp(q, "key", 3)) { free(key); key = v; v = NULL; }
                else if (kl == 4 && !memcmp(q, "mode", 4) && v) {
                    if (!strcmp(v, "ro")) flags = (flags & ~(SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)) | SQLITE_OPEN_READONLY;
                    else if (!strcmp(v, "rw")) flags &= ~SQLITE_OPEN_CREATE;
                    else if (!strcmp(v, "memory")) mem = 1;
                }
                free(v);
            }
            q = amp;
        }
    } else path = dups(fn);
    if (!path) return set_err(db, SQLITE_NOMEM, "out of memory");
    if (!*path || !strcmp(path, ":memory:")) mem = 1;
    if (mem) { free(path); path = temp_dir(); db->tmp = 1; if (!path) { free(key); return set_err(db, SQLITE_CANTOPEN, "unable to open database file"); } }
    if (!db->tmp && exists(path) && !is_dir(path)) {
        free(key); free(path);
        return set_err(db, SQLITE_CANTOPEN, "unable to open database file: an HDGL-SQL database is a directory, and this is a file");
    }
    if (!db->tmp && !exists(path) && !(flags & SQLITE_OPEN_CREATE)) { free(key); free(path); return set_err(db, SQLITE_CANTOPEN, "unable to open database file"); }
    if (!getenv("HDGL_VERBOSE")) zchg_store_quiet = 1;   /* a library prints nothing */
    const char *secret = key ? key : getenv("HDGL_KEY");
    if (!secret || !*secret) secret = "hdgl-sql";
    if (hdgl_open(path, secret, &db->h) != HDGL_OK) { free(key); free(path); db->h = NULL; return set_err(db, SQLITE_CANTOPEN, "unable to open database file"); }
    hdgl_set_strict_tables(db->h, 1);
    free(key);
    db->path = path;
    {   /* path \0 params \0\0 */
        size_t pl = strlen(path);
        db->fname = (char *)calloc(pl + prm.n + 4, 1);
        if (db->fname) { memcpy(db->fname, path, pl); if (prm.n) memcpy(db->fname + pl + 1, prm.s, prm.n); }
    }
    free(prm.s); prm.s = NULL;
    db->ro = (flags & SQLITE_OPEN_READONLY) != 0;
    db->ext_on = (flags & SQLITE_OPEN_EXRESCODE) != 0;
    if (zchg_store_seal_state(hdgl_store(db->h)) != 1) {
        hdgl_close(db->h); db->h = NULL;
        return set_err(db, SQLITE_NOTADB, "file is not a database (its signs do not match this key)");
    }
    return ok(db);
}
int sqlite3_open(const char *filename, sqlite3 **db) { return sqlite3_open_v2(filename, db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL); }

static void ext_db_free(sqlite3 *db);
static int ext_prepare(sqlite3 *db, const char *p, const char *te, sqlite3_stmt **out);
static void st_tmp_clear(sqlite3_stmt *st);
static void ext_st_free(sqlite3_stmt *st);
static sqlite3_uint64 now_ns(void);
static void db_free(sqlite3 *db) {
    if (db->tcb && (db->tmask & SQLITE_TRACE_CLOSE)) db->tcb(SQLITE_TRACE_CLOSE, db->tctx, db, NULL);
    if (db->h && hdgl_in_batch(db->h)) hdgl_exec(db->h, "ROLLBACK", NULL, NULL, NULL);   /* as sqlite3: uncommitted work is undone at close */
    if (db->h) hdgl_close(db->h);
    if (db->tmp && db->path) remove_dir(db->path);
    ext_db_free(db);
    free(db->path); free(db->msg); free(db);
}
int sqlite3_close(sqlite3 *db) {
    if (!db) return SQLITE_OK;
    if (db->nstmt) return set_err(db, SQLITE_BUSY, "unable to close due to unfinalized statements or unfinished backups");
    db_free(db); return SQLITE_OK;
}
int sqlite3_close_v2(sqlite3 *db) {
    if (!db) return SQLITE_OK;
    if (db->nstmt) { db->closing = 1; return SQLITE_OK; }   /* closes with its last statement */
    db_free(db); return SQLITE_OK;
}

int sqlite3_errcode(sqlite3 *db) { return db ? db->err : SQLITE_NOMEM; }
int sqlite3_extended_errcode(sqlite3 *db) { return db ? db->xerr : SQLITE_NOMEM; }
const char *sqlite3_errmsg(sqlite3 *db) { return !db ? "out of memory" : db->msg ? db->msg : sqlite3_errstr(db->err); }
int sqlite3_extended_result_codes(sqlite3 *db, int onoff) { if (!db) return SQLITE_MISUSE; db->ext_on = onoff != 0; return SQLITE_OK; }
int sqlite3_changes(sqlite3 *db) { return db && db->h ? hdgl_changes(db->h) : 0; }
sqlite3_int64 sqlite3_changes64(sqlite3 *db) { return sqlite3_changes(db); }
int sqlite3_total_changes(sqlite3 *db) { return db && db->h ? (int)hdgl_total_changes(db->h) : 0; }
sqlite3_int64 sqlite3_total_changes64(sqlite3 *db) { return db && db->h ? hdgl_total_changes(db->h) : 0; }
sqlite3_int64 sqlite3_last_insert_rowid(sqlite3 *db) { return db && db->h ? hdgl_last_rowid(db->h) : 0; }
int sqlite3_get_autocommit(sqlite3 *db) { return db && db->h ? !hdgl_in_batch(db->h) : 1; }
int sqlite3_txn_state(sqlite3 *db, const char *schema) { (void)schema; return db && db->h && hdgl_in_batch(db->h) ? SQLITE_TXN_WRITE : SQLITE_TXN_NONE; }
int sqlite3_busy_timeout(sqlite3 *db, int ms) { (void)ms; return ok(db); }      /* one writer per store: never busy */
int sqlite3_busy_handler(sqlite3 *db, int (*cb)(void *, int), void *arg) { (void)cb; (void)arg; return ok(db); }
void sqlite3_interrupt(sqlite3 *db) { (void)db; }
int sqlite3_limit(sqlite3 *db, int id, int v) { (void)db; (void)v; return id == 0 ? 1000000000 : 1000000; }
/* the switches are accepted and reported back; none changes how HDGL-SQL runs */
int sqlite3_db_config(sqlite3 *db, int op, ...) {
    va_list ap; va_start(ap, op);
    if (op != 1000 && op != 1001) {                 /* MAINDBNAME, LOOKASIDE: other argument shapes */
        int v = va_arg(ap, int); int *r = va_arg(ap, int *);
        if (r) *r = v > 0 ? 1 : 0;
    }
    va_end(ap);
    return db ? ok(db) : SQLITE_MISUSE;
}
static const char no_fname[4] = { 0, 0, 0, 0 };
const char *sqlite3_db_filename(sqlite3 *db, const char *name) {
    if (name && sqlite3_stricmp(name, "main")) return NULL;
    return db && !db->tmp && db->fname ? db->fname : no_fname;
}
int sqlite3_db_readonly(sqlite3 *db, const char *name) { (void)name; return db ? db->ro : -1; }
int sqlite3_trace_v2(sqlite3 *db, unsigned mask, int (*cb)(unsigned, void *, void *, void *), void *ctx) {
    if (!db) return SQLITE_MISUSE;
    db->tmask = cb ? mask : 0; db->tcb = cb; db->tctx = ctx; return SQLITE_OK;
}
void sqlite3_progress_handler(sqlite3 *db, int n, int (*cb)(void *), void *arg) { (void)db; (void)n; (void)cb; (void)arg; }
int sqlite3_set_authorizer(sqlite3 *db, int (*cb)(void *, int, const char *, const char *, const char *, const char *), void *arg) {
    (void)arg;
    if (!cb) return ok(db);
    return set_err(db, SQLITE_ERROR, "authorizer callbacks are not served by HDGL-SQL");
}
int sqlite3_enable_load_extension(sqlite3 *db, int onoff) { return onoff ? set_err(db, SQLITE_ERROR, "extensions are not served by HDGL-SQL") : ok(db); }
int sqlite3_load_extension(sqlite3 *db, const char *f, const char *p, char **em) {
    (void)f; (void)p;
    if (em) *em = dups("extensions are not served by HDGL-SQL");
    return set_err(db, SQLITE_ERROR, "extensions are not served by HDGL-SQL");
}
sqlite3_stmt *sqlite3_next_stmt(sqlite3 *db, sqlite3_stmt *st) { return st ? st->next : db ? db->stmts : NULL; }

/* ------------------------------------------------------------- statements */

int sqlite3_prepare_v3(sqlite3 *db, const char *sql, int nbyte, unsigned flags, sqlite3_stmt **out, const char **tail) {
    (void)flags;
    if (out) *out = NULL;
    if (!db || !sql || !out) return SQLITE_MISUSE;
    if (!db->h) return set_err(db, SQLITE_MISUSE, "the database is not open");
    size_t n = nbyte < 0 ? strlen(sql) : strnlen(sql, (size_t)nbyte);
    const char *e = sql + n, *p = skip_ws(sql, e);
    const char *end = stmt_end(p, e);
    if (tail) *tail = end < e ? end + 1 : e;
    const char *te = end; while (te > p && isspace((unsigned char)te[-1])) te--;
    if (te <= p) return ok(db);                    /* no SQL: no statement */
    { int r = ext_prepare(db, p, te, out); if (r >= 0) return r; }   /* PRAGMA: answered here */
    char **names = NULL; int npar = 0;
    char *text = number_params(p, te, &names, &npar);
    hdgl_stmt *h = NULL; char *err = NULL;
    int rc = hdgl_prepare(db->h, text, &h, &err);
    free(text);
    if (rc != HDGL_OK) {
        for (int i = 0; i < npar; i++) free(names ? names[i] : NULL);
        free(names);
        rc = set_err(db, code_of(err), err ? err : "SQL logic error");
        hdgl_free(err);
        return rc;
    }
    sqlite3_stmt *st = (sqlite3_stmt *)calloc(1, sizeof *st);
    if (!st) { hdgl_finalize(h); return set_err(db, SQLITE_NOMEM, "out of memory"); }
    st->db = db; st->h = h; st->sql = dupn(p, (size_t)(te - p));
    st->npar = hdgl_bind_count(h) > npar ? hdgl_bind_count(h) : npar;
    if (npar < st->npar) { names = (char **)realloc(names, sizeof(char *) * (size_t)st->npar); for (int i = npar; i < st->npar; i++) names[i] = NULL; }
    st->pname = names;
    st->kind = kind_of(p, te);
    if (!sqlite3_strnicmp(p, "EXPLAIN", 7)) st->explain = 1;
    st->next = db->stmts; db->stmts = st; db->nstmt++;
    *out = st;
    return ok(db);
}
int sqlite3_prepare_v2(sqlite3 *db, const char *sql, int nbyte, sqlite3_stmt **st, const char **tail) { return sqlite3_prepare_v3(db, sql, nbyte, 0, st, tail); }
int sqlite3_prepare(sqlite3 *db, const char *sql, int nbyte, sqlite3_stmt **st, const char **tail) { return sqlite3_prepare_v3(db, sql, nbyte, 0, st, tail); }

static int is_word(const char *sql, const char *w) {
    while (*sql && isspace((unsigned char)*sql)) sql++;
    size_t l = strlen(w);
    return !sqlite3_strnicmp(sql, w, (int)l) && !isalnum((unsigned char)sql[l]) && sql[l] != '_';
}
static int step_inner(sqlite3_stmt *st);
int sqlite3_step(sqlite3_stmt *st) {
    if (!st) return SQLITE_MISUSE;
    sqlite3 *db = st->db;
    st_tmp_clear(st);
    if (st->cr) {
        if (st->last != SQLITE_ROW) st->cr->pos = -1;
        if (++st->cr->pos < st->cr->nrows) { ok(db); return st->last = SQLITE_ROW; }
        ok(db); return st->last = SQLITE_DONE;
    }
    int first = st->last != SQLITE_ROW;
    if (first) {
        if (db->trace_cb) db->trace_cb(db->trace_arg, st->sql);
        if (db->prof_cb) st->t0 = now_ns();
        if (st->kind == 2 && db->commit_cb && (is_word(st->sql, "COMMIT") || is_word(st->sql, "END")) && hdgl_in_batch(db->h)
            && db->commit_cb(db->commit_arg)) {        /* the hook turns the COMMIT into a ROLLBACK */
            hdgl_exec(db->h, "ROLLBACK", NULL, NULL, NULL);
            if (db->rollback_cb) db->rollback_cb(db->rollback_arg);
            return st->last = set_err(db, SQLITE_CONSTRAINT | (2 << 8), "constraint failed");
        }
    }
    int was_tx = hdgl_in_batch(db->h);
    int rc = step_inner(st);
    if (rc == SQLITE_DONE) {
        if (db->prof_cb) db->prof_cb(db->prof_arg, st->sql, now_ns() - st->t0);
        if (st->kind == 1 && !was_tx && db->commit_cb) db->commit_cb(db->commit_arg);       /* an autocommit write */
        if (st->kind == 2 && was_tx && !hdgl_in_batch(db->h) && is_word(st->sql, "ROLLBACK") && db->rollback_cb) db->rollback_cb(db->rollback_arg);
    }
    return rc;
}
static int step_inner(sqlite3_stmt *st) {
    sqlite3 *db = st->db;
    if (db->ro && st->kind == 1) return st->last = set_err(db, SQLITE_READONLY, "attempt to write a readonly database");
    if (db->tcb && (db->tmask & SQLITE_TRACE_STMT) && st->last != SQLITE_ROW) db->tcb(SQLITE_TRACE_STMT, db->tctx, st, st->sql);
    int rc = hdgl_step(st->h);
    if (rc == HDGL_ROW) { ok(db); return st->last = SQLITE_ROW; }
    if (rc == HDGL_DONE) { ok(db); return st->last = SQLITE_DONE; }
    const char *m = hdgl_errmsg(db->h);
    int x = hdgl_extended_errcode(db->h);
    return st->last = set_err(db, x ? x : code_of(m), m);
}
int sqlite3_reset(sqlite3_stmt *st) {
    if (!st) return SQLITE_OK;
    int was = st->last;
    st_tmp_clear(st);
    if (st->cr) st->cr->pos = -1; else hdgl_reset(st->h);
    st->last = 0;
    return was == SQLITE_ROW || was == SQLITE_DONE || was == 0 ? SQLITE_OK : (st->db->ext_on ? was : (was & 0xff));
}
int sqlite3_finalize(sqlite3_stmt *st) {
    if (!st) return SQLITE_OK;
    sqlite3 *db = st->db;
    int was = st->last;
    for (sqlite3_stmt **pp = &db->stmts; *pp; pp = &(*pp)->next) if (*pp == st) { *pp = st->next; break; }
    if (st->h) hdgl_finalize(st->h);
    ext_st_free(st);
    for (int i = 0; i < st->npar; i++) free(st->pname ? st->pname[i] : NULL);
    free(st->pname); free(st->sql); free(st);
    db->nstmt--;
    if (db->closing && !db->nstmt) { db_free(db); return SQLITE_OK; }
    return was == SQLITE_ROW || was == SQLITE_DONE || was == 0 ? SQLITE_OK : (db->ext_on ? was : (was & 0xff));
}
int sqlite3_clear_bindings(sqlite3_stmt *st) { if (st && st->h) for (int i = 1; i <= st->npar; i++) hdgl_bind_null(st->h, i); return SQLITE_OK; }
const char *sqlite3_sql(sqlite3_stmt *st) { return st ? st->sql : NULL; }
char *sqlite3_expanded_sql(sqlite3_stmt *st) { return st ? dups(st->sql) : NULL; }
sqlite3 *sqlite3_db_handle(sqlite3_stmt *st) { return st ? st->db : NULL; }
int sqlite3_stmt_readonly(sqlite3_stmt *st) { return st ? st->kind == 0 : 1; }
int sqlite3_stmt_busy(sqlite3_stmt *st) { return st && st->last == SQLITE_ROW; }
int sqlite3_data_count(sqlite3_stmt *st) { return st && st->last == SQLITE_ROW ? sqlite3_column_count(st) : 0; }

int sqlite3_bind_parameter_count(sqlite3_stmt *st) { return st ? st->npar : 0; }
const char *sqlite3_bind_parameter_name(sqlite3_stmt *st, int i) { return st && i >= 1 && i <= st->npar && st->pname ? st->pname[i - 1] : NULL; }
int sqlite3_bind_parameter_index(sqlite3_stmt *st, const char *name) {
    if (!st || !name || !st->pname) return 0;
    for (int i = 0; i < st->npar; i++) if (st->pname[i] && !strcmp(st->pname[i], name)) return i + 1;
    return 0;
}
static int bind_rc(sqlite3_stmt *st, int i, int rc) {
    if (!st->h) return set_err(st->db, SQLITE_RANGE, "column index out of range");
    if (i < 1 || i > st->npar) return set_err(st->db, SQLITE_RANGE, "column index out of range");
    return rc == HDGL_OK ? SQLITE_OK : set_err(st->db, SQLITE_ERROR, "bind failed");
}
int sqlite3_bind_null(sqlite3_stmt *st, int i) { if (!st) return SQLITE_MISUSE; return bind_rc(st, i, hdgl_bind_null(st->h, i)); }
int sqlite3_bind_int64(sqlite3_stmt *st, int i, sqlite3_int64 v) { if (!st) return SQLITE_MISUSE; return bind_rc(st, i, hdgl_bind_int(st->h, i, v)); }
int sqlite3_bind_int(sqlite3_stmt *st, int i, int v) { return sqlite3_bind_int64(st, i, v); }
int sqlite3_bind_double(sqlite3_stmt *st, int i, double v) { if (!st) return SQLITE_MISUSE; return bind_rc(st, i, hdgl_bind_double(st->h, i, v)); }
static void done_with(const void *p, void (*d)(void *)) { if (d && d != SQLITE_STATIC && d != SQLITE_TRANSIENT) d((void *)p); }
int sqlite3_bind_text64(sqlite3_stmt *st, int i, const char *s, sqlite3_uint64 n, void (*d)(void *), unsigned char enc) {
    if (!st) { done_with(s, d); return SQLITE_MISUSE; }
    if (enc != SQLITE_UTF8) { done_with(s, d); return set_err(st->db, SQLITE_ERROR, "only UTF-8 text is served"); }
    int rc = bind_rc(st, i, hdgl_bind_text(st->h, i, s, s ? (int)n : 0));   /* copied */
    done_with(s, d);
    return rc;
}
int sqlite3_bind_text(sqlite3_stmt *st, int i, const char *s, int n, void (*d)(void *)) {
    return sqlite3_bind_text64(st, i, s, n < 0 ? (s ? strlen(s) : 0) : (sqlite3_uint64)n, d, SQLITE_UTF8);
}
int sqlite3_bind_blob64(sqlite3_stmt *st, int i, const void *p, sqlite3_uint64 n, void (*d)(void *)) {
    (void)i; (void)n; done_with(p, d);
    return st ? set_err(st->db, SQLITE_MISMATCH, "BLOB values are not served by HDGL-SQL (rows are JSON text)") : SQLITE_MISUSE;
}
int sqlite3_bind_blob(sqlite3_stmt *st, int i, const void *p, int n, void (*d)(void *)) { return sqlite3_bind_blob64(st, i, p, (sqlite3_uint64)(n < 0 ? 0 : n), d); }
int sqlite3_bind_zeroblob(sqlite3_stmt *st, int i, int n) { return sqlite3_bind_blob64(st, i, NULL, (sqlite3_uint64)n, NULL); }

static void val_textify(sqlite3_value *v);
static const struct sqlite3_value *cr_cell(sqlite3_stmt *st, int i) {
    struct crs *c = st->cr;
    if (st->last != SQLITE_ROW || c->pos < 0 || c->pos >= c->nrows || i < 0 || i >= c->ncol) return NULL;
    return &c->cells[c->pos * c->ncol + i];
}
int sqlite3_column_count(sqlite3_stmt *st) { return !st ? 0 : st->cr ? st->cr->ncol : hdgl_column_count(st->h); }
const char *sqlite3_column_name(sqlite3_stmt *st, int i) {
    if (!st) return NULL;
    if (st->cr) return i >= 0 && i < st->cr->ncol ? st->cr->names[i] : NULL;
    return hdgl_column_name(st->h, i);
}
const char *sqlite3_column_decltype(sqlite3_stmt *st, int i) { return st && st->h ? hdgl_column_decltype(st->h, i) : NULL; }
int sqlite3_column_type(sqlite3_stmt *st, int i) {
    if (!st) return SQLITE_NULL;
    if (st->cr) { const struct sqlite3_value *v = cr_cell(st, i); return v ? v->t : SQLITE_NULL; }
    return hdgl_column_type(st->h, i);
}
sqlite3_int64 sqlite3_column_int64(sqlite3_stmt *st, int i) {
    if (!st) return 0;
    if (st->cr) { const struct sqlite3_value *v = cr_cell(st, i); return !v ? 0 : v->t == SQLITE_TEXT ? strtoll(v->s, NULL, 10) : v->t == SQLITE_FLOAT ? (sqlite3_int64)v->r : v->i; }
    return hdgl_column_int(st->h, i);
}
int sqlite3_column_int(sqlite3_stmt *st, int i) { return (int)sqlite3_column_int64(st, i); }
double sqlite3_column_double(sqlite3_stmt *st, int i) {
    if (!st) return 0;
    if (st->cr) { const struct sqlite3_value *v = cr_cell(st, i); return !v ? 0 : v->t == SQLITE_TEXT ? strtod(v->s, NULL) : v->t == SQLITE_INTEGER ? (double)v->i : v->r; }
    return hdgl_column_double(st->h, i);
}
const unsigned char *sqlite3_column_text(sqlite3_stmt *st, int i) {
    if (!st) return NULL;
    if (st->cr) { struct sqlite3_value *v = (struct sqlite3_value *)cr_cell(st, i); if (!v || v->t == SQLITE_NULL) return NULL; val_textify(v); return (const unsigned char *)v->s; }
    return (const unsigned char *)hdgl_column_text(st->h, i, NULL);
}
const void *sqlite3_column_blob(sqlite3_stmt *st, int i) { return sqlite3_column_text(st, i); }
int sqlite3_column_bytes(sqlite3_stmt *st, int i) {
    if (!st) return 0;
    if (st->cr) { struct sqlite3_value *v = (struct sqlite3_value *)cr_cell(st, i); if (!v || v->t == SQLITE_NULL) return 0; val_textify(v); return v->n; }
    int n = 0; hdgl_column_text(st->h, i, &n); return n;
}

/* ------------------------------------------------------------------- exec */

int sqlite3_exec(sqlite3 *db, const char *sql, sqlite3_callback cb, void *arg, char **errmsg) {
    if (errmsg) *errmsg = NULL;
    if (!db) return SQLITE_MISUSE;
    const char *p = sql ? sql : "";
    int rc = SQLITE_OK;
    while (*p) {
        sqlite3_stmt *st = NULL; const char *tail = NULL;
        rc = sqlite3_prepare_v2(db, p, -1, &st, &tail);
        if (rc != SQLITE_OK) break;
        p = tail;
        if (!st) continue;
        char **vals = NULL, **names = NULL; int nc = 0;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            if (!cb) continue;
            if (!vals) {
                nc = sqlite3_column_count(st);
                vals = (char **)calloc((size_t)(nc ? nc : 1), sizeof(char *));
                names = (char **)calloc((size_t)(nc ? nc : 1), sizeof(char *));
                for (int i = 0; i < nc; i++) names[i] = (char *)sqlite3_column_name(st, i);
            }
            for (int i = 0; i < nc; i++) vals[i] = (char *)sqlite3_column_text(st, i);
            if (cb(arg, nc, vals, names)) { rc = set_err(db, SQLITE_ABORT, "query aborted"); break; }
        }
        free(vals); free(names);
        if (rc == SQLITE_DONE) rc = SQLITE_OK;
        sqlite3_finalize(st);
        if (rc != SQLITE_OK) break;
    }
    if (rc != SQLITE_OK && errmsg) *errmsg = dups(sqlite3_errmsg(db));
    if (rc == SQLITE_OK) ok(db);
    return rc;
}

/* ---------------------------------------------- refused, with an error code */

/* ------------------------------------------------------------------ values */

static void val_clear(sqlite3_value *v) {
    if (v->owns) free(v->s);
    free(v->u16);
    memset(v, 0, sizeof *v);
}
static void val_set_text(sqlite3_value *v, const char *s, int n) {
    v->t = SQLITE_TEXT; v->s = dupn(s ? s : "", (size_t)(n < 0 ? 0 : n)); v->n = n < 0 ? 0 : n; v->owns = 1;
}

int sqlite3_value_type(sqlite3_value *v) { return v ? v->t ? v->t : SQLITE_NULL : SQLITE_NULL; }
int sqlite3_value_numeric_type(sqlite3_value *v) {
    if (!v || v->t != SQLITE_TEXT) return sqlite3_value_type(v);
    char *e; const char *s = v->s; while (isspace((unsigned char)*s)) s++;
    if (!*s) return SQLITE_TEXT;
    long long i = strtoll(s, &e, 10); while (isspace((unsigned char)*e)) e++;
    if (!*e) { v->t = SQLITE_INTEGER; v->i = i; return SQLITE_INTEGER; }
    double r = strtod(s, &e); while (isspace((unsigned char)*e)) e++;
    if (!*e) { v->t = SQLITE_FLOAT; v->r = r; return SQLITE_FLOAT; }
    return SQLITE_TEXT;
}
sqlite3_int64 sqlite3_value_int64(sqlite3_value *v) {
    if (!v) return 0;
    switch (v->t) { case SQLITE_INTEGER: return v->i; case SQLITE_FLOAT: return (sqlite3_int64)v->r; case SQLITE_TEXT: return strtoll(v->s, NULL, 10); default: return 0; }
}
int sqlite3_value_int(sqlite3_value *v) { return (int)sqlite3_value_int64(v); }
double sqlite3_value_double(sqlite3_value *v) {
    if (!v) return 0;
    switch (v->t) { case SQLITE_INTEGER: return (double)v->i; case SQLITE_FLOAT: return v->r; case SQLITE_TEXT: return strtod(v->s, NULL); default: return 0; }
}
/* numbers as text: the text sqlite3 gives them */
static void val_textify(sqlite3_value *v) {
    if (v->s || v->t == SQLITE_NULL || !v->t) return;
    char b[64];
    if (v->t == SQLITE_INTEGER) snprintf(b, sizeof b, "%lld", (long long)v->i);
    else { snprintf(b, sizeof b, "%.15g", v->r); if (strtod(b, NULL) != v->r) snprintf(b, sizeof b, "%.17g", v->r);
           if (!strpbrk(b, ".eEni")) strcat(b, ".0"); }
    v->s = dups(b); v->n = (int)strlen(b); v->owns = 1;
}
const unsigned char *sqlite3_value_text(sqlite3_value *v) { if (!v || v->t == SQLITE_NULL || !v->t) return NULL; val_textify(v); return (const unsigned char *)v->s; }
const void *sqlite3_value_blob(sqlite3_value *v) { return sqlite3_value_text(v); }
int sqlite3_value_bytes(sqlite3_value *v) { if (!sqlite3_value_text(v)) return 0; return v->n; }
int sqlite3_value_subtype(sqlite3_value *v) { (void)v; return 0; }
int sqlite3_value_encoding(sqlite3_value *v) { (void)v; return SQLITE_UTF8; }
int sqlite3_value_frombind(sqlite3_value *v) { return v ? v->frombind : 0; }
int sqlite3_value_nochange(sqlite3_value *v) { (void)v; return 0; }
void *sqlite3_value_pointer(sqlite3_value *v, const char *type) { (void)v; (void)type; return NULL; }
sqlite3_value *sqlite3_value_dup(const sqlite3_value *v) {
    if (!v) return NULL;
    sqlite3_value *d = (sqlite3_value *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->t = v->t; d->i = v->i; d->r = v->r;
    if (v->s) { d->s = dupn(v->s, (size_t)v->n); d->n = v->n; d->owns = 1; }
    return d;
}
void sqlite3_value_free(sqlite3_value *v) { if (v) { val_clear(v); free(v); } }

/* UTF-16 <-> UTF-8 */
static int native_be(void) { unsigned short x = 1; return *(unsigned char *)&x == 0; }
static unsigned rd16(const unsigned char *p, int be) { return be ? (unsigned)(p[0] << 8 | p[1]) : (unsigned)(p[1] << 8 | p[0]); }
static void wr16(unsigned char *p, unsigned u, int be) { if (be) { p[0] = (unsigned char)(u >> 8); p[1] = (unsigned char)u; } else { p[0] = (unsigned char)u; p[1] = (unsigned char)(u >> 8); } }
/* nbytes < 0: up to a 0 unit. Returns malloc'd UTF-8. */
static char *u16to8(const void *src, int nbytes, int be, int *outlen) {
    const unsigned char *p = (const unsigned char *)src;
    size_t units = 0;
    if (!p) { if (outlen) *outlen = 0; return NULL; }
    if (nbytes < 0) { while (rd16(p + 2 * units, be)) units++; } else units = (size_t)nbytes / 2;
    char *o = (char *)malloc(units * 3 + 1), *w = o;
    if (!o) return NULL;
    for (size_t k = 0; k < units; k++) {
        unsigned c = rd16(p + 2 * k, be);
        if (c >= 0xD800 && c < 0xDC00 && k + 1 < units) {
            unsigned d = rd16(p + 2 * (k + 1), be);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); k++; }
        }
        if (c < 0x80) *w++ = (char)c;
        else if (c < 0x800) { *w++ = (char)(0xC0 | c >> 6); *w++ = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { *w++ = (char)(0xE0 | c >> 12); *w++ = (char)(0x80 | (c >> 6 & 63)); *w++ = (char)(0x80 | (c & 63)); }
        else { *w++ = (char)(0xF0 | c >> 18); *w++ = (char)(0x80 | (c >> 12 & 63)); *w++ = (char)(0x80 | (c >> 6 & 63)); *w++ = (char)(0x80 | (c & 63)); }
    }
    *w = 0;
    if (outlen) *outlen = (int)(w - o);
    return o;
}
static unsigned u8next(const unsigned char **pp, const unsigned char *e) {
    const unsigned char *p = *pp; unsigned c = *p++;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (extra) c &= (unsigned)(0x3F >> extra);
    while (extra-- && p < e && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 63);
    *pp = p; return c;
}
/* UTF-16 units that n bytes of UTF-8 make */
static size_t u8units(const char *s, size_t n) {
    const unsigned char *p = (const unsigned char *)s, *e = p + n; size_t u = 0;
    while (p < e) { unsigned c = u8next(&p, e); u += c >= 0x10000 ? 2 : 1; }
    return u;
}
static void *u8to16(const char *s, size_t n, int be, int *nbytes) {
    size_t u = u8units(s, n);
    unsigned char *o = (unsigned char *)malloc(u * 2 + 2), *w = o;
    if (!o) return NULL;
    const unsigned char *p = (const unsigned char *)s, *e = p + n;
    while (p < e) {
        unsigned c = u8next(&p, e);
        if (c >= 0x10000) { c -= 0x10000; wr16(w, 0xD800 + (c >> 10), be); wr16(w + 2, 0xDC00 + (c & 0x3FF), be); w += 4; }
        else { wr16(w, c, be); w += 2; }
    }
    w[0] = w[1] = 0;
    if (nbytes) *nbytes = (int)(w - o);
    return o;
}
static const void *val16(sqlite3_value *v, int be) {
    const unsigned char *t = sqlite3_value_text(v);
    if (!t) return NULL;
    free(v->u16); v->u16 = u8to16((const char *)t, (size_t)v->n, be, NULL);
    return v->u16;
}
const void *sqlite3_value_text16(sqlite3_value *v) { return val16(v, native_be()); }
const void *sqlite3_value_text16le(sqlite3_value *v) { return val16(v, 0); }
const void *sqlite3_value_text16be(sqlite3_value *v) { return val16(v, 1); }
int sqlite3_value_bytes16(sqlite3_value *v) { const unsigned char *t = sqlite3_value_text(v); return t ? (int)u8units((const char *)t, (size_t)v->n) * 2 : 0; }

/* -------------------------------------------- per-statement scratch memory */

static void *st_tmp(sqlite3_stmt *st, void *p) {
    if (!p) return NULL;
    if (st->ntmp == st->ctmp) { st->ctmp = st->ctmp ? st->ctmp * 2 : 8; st->tmp = (void **)realloc(st->tmp, sizeof(void *) * (size_t)st->ctmp); if (!st->tmp) abort(); }
    st->tmp[st->ntmp++] = p; return p;
}
static void *st_keep(sqlite3_stmt *st, void *p) {
    if (!p) return NULL;
    if (st->nkeep == st->ckeep) { st->ckeep = st->ckeep ? st->ckeep * 2 : 8; st->keep = (void **)realloc(st->keep, sizeof(void *) * (size_t)st->ckeep); if (!st->keep) abort(); }
    st->keep[st->nkeep++] = p; return p;
}
static void st_tmp_clear(sqlite3_stmt *st) {
    for (int i = 0; i < st->ntmp; i++) free(st->tmp[i]);
    st->ntmp = 0;
    for (int i = 0; i < st->ncv; i++) val_clear(&st->cv[i]);
}
static void crs_free(struct crs *c) {
    if (!c) return;
    for (int i = 0; i < c->ncol; i++) free(c->names[i]);
    for (int i = 0; i < c->nrows * c->ncol; i++) val_clear(&c->cells[i]);
    free(c->names); free(c->cells); free(c);
}
static void ext_st_free(sqlite3_stmt *st) {
    st_tmp_clear(st);
    free(st->tmp);
    for (int i = 0; i < st->nkeep; i++) free(st->keep[i]);
    free(st->keep); free(st->cv);
    crs_free(st->cr);
}

/* ------------------------------------------------- columns, more of them */

sqlite3_value *sqlite3_column_value(sqlite3_stmt *st, int i) {
    if (!st) return NULL;
    int n = sqlite3_column_count(st);
    if (n > st->ncv) { st->cv = (sqlite3_value *)realloc(st->cv, sizeof(sqlite3_value) * (size_t)n); if (!st->cv) abort(); memset(st->cv + st->ncv, 0, sizeof(sqlite3_value) * (size_t)(n - st->ncv)); st->ncv = n; }
    if (i < 0 || i >= n) return NULL;
    sqlite3_value *v = &st->cv[i];
    val_clear(v);
    v->t = sqlite3_column_type(st, i);
    if (v->t == SQLITE_INTEGER) v->i = sqlite3_column_int64(st, i);
    else if (v->t == SQLITE_FLOAT) v->r = sqlite3_column_double(st, i);
    else if (v->t == SQLITE_TEXT || v->t == SQLITE_BLOB) { const unsigned char *t = sqlite3_column_text(st, i); v->s = (char *)t; v->n = sqlite3_column_bytes(st, i); }
    return v;
}
const void *sqlite3_column_text16(sqlite3_stmt *st, int i) {
    const unsigned char *t = sqlite3_column_text(st, i);
    return t ? st_tmp(st, u8to16((const char *)t, (size_t)sqlite3_column_bytes(st, i), native_be(), NULL)) : NULL;
}
int sqlite3_column_bytes16(sqlite3_stmt *st, int i) {
    const unsigned char *t = sqlite3_column_text(st, i);
    return t ? (int)u8units((const char *)t, (size_t)sqlite3_column_bytes(st, i)) * 2 : 0;
}
static const void *keep16(sqlite3_stmt *st, const char *s) { return s ? st_keep(st, u8to16(s, strlen(s), native_be(), NULL)) : NULL; }
const void *sqlite3_column_name16(sqlite3_stmt *st, int i) { return keep16(st, sqlite3_column_name(st, i)); }
const void *sqlite3_column_decltype16(sqlite3_stmt *st, int i) { return keep16(st, sqlite3_column_decltype(st, i)); }
const char *sqlite3_column_table_name(sqlite3_stmt *st, int i) { return st && st->h ? hdgl_column_table(st->h, i) : NULL; }
const char *sqlite3_column_origin_name(sqlite3_stmt *st, int i) { return st && st->h ? hdgl_column_origin(st->h, i) : NULL; }
const char *sqlite3_column_database_name(sqlite3_stmt *st, int i) { return sqlite3_column_table_name(st, i) ? "main" : NULL; }
const void *sqlite3_column_table_name16(sqlite3_stmt *st, int i) { return keep16(st, sqlite3_column_table_name(st, i)); }
#ifdef SQLITE_ENABLE_NORMALIZE
/* the statement with its literals as ? and its spaces folded (SQLITE_ENABLE_NORMALIZE builds) */
const char *sqlite3_normalized_sql(sqlite3_stmt *st) {
    if (!st || !st->sql) return NULL;
    const char *p = st->sql; size_t n = strlen(p);
    char *o = (char *)malloc(n + 2), *w = o; int sp = 0;
    if (!o) return NULL;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c)) { sp = 1; p++; continue; }
        if (sp && w > o) *w++ = ' ';
        sp = 0;
        if (c == '\'') { p++; while (*p && !(*p == '\'' && p[1] != '\'')) p += (*p == '\'') ? 2 : 1; if (*p) p++; *w++ = '?'; continue; }
        if (isdigit(c) && !(w > o && (isalnum((unsigned char)w[-1]) || w[-1] == '_'))) {
            while (isalnum((unsigned char)*p) || *p == '.') p++; *w++ = '?'; continue; }
        if (c == '"' || c == '`' || c == '[') { char e = c == '[' ? ']' : (char)c; *w++ = *p++; while (*p && *p != e) *w++ = *p++; if (*p) *w++ = *p++; continue; }
        *w++ = *p++;
    }
    while (w > o && (w[-1] == ';')) w--;
    *w++ = ';'; *w = 0;
    return (const char *)st_keep(st, o);
}
#endif
const void *sqlite3_column_origin_name16(sqlite3_stmt *st, int i) { return keep16(st, sqlite3_column_origin_name(st, i)); }
const void *sqlite3_column_database_name16(sqlite3_stmt *st, int i) { return keep16(st, sqlite3_column_database_name(st, i)); }

int sqlite3_bind_value(sqlite3_stmt *st, int i, const sqlite3_value *v) {
    switch (v ? v->t : SQLITE_NULL) {
    case SQLITE_INTEGER: return sqlite3_bind_int64(st, i, v->i);
    case SQLITE_FLOAT: return sqlite3_bind_double(st, i, v->r);
    case SQLITE_TEXT: return sqlite3_bind_text(st, i, v->s, v->n, SQLITE_TRANSIENT);
    case SQLITE_BLOB: return sqlite3_bind_blob(st, i, v->s, v->n, SQLITE_TRANSIENT);
    default: return sqlite3_bind_null(st, i);
    }
}
int sqlite3_bind_text16(sqlite3_stmt *st, int i, const void *s, int n, void (*d)(void *)) {
    int l = 0; char *u = u16to8(s, n, native_be(), &l);
    done_with(s, d);
    if (!s) return sqlite3_bind_null(st, i);
    int rc = sqlite3_bind_text(st, i, u ? u : "", l, SQLITE_TRANSIENT);
    free(u); return rc;
}
int sqlite3_bind_zeroblob64(sqlite3_stmt *st, int i, sqlite3_uint64 n) { return sqlite3_bind_blob64(st, i, NULL, n, NULL); }
/* a pointer is NULL to SQL (sqlite3 too): bound as NULL, handed back at once */
int sqlite3_bind_pointer(sqlite3_stmt *st, int i, void *p, const char *type, void (*d)(void *)) {
    (void)type; int rc = sqlite3_bind_null(st, i); if (d) d(p); return rc;
}
int sqlite3_transfer_bindings(sqlite3_stmt *from, sqlite3_stmt *to) { (void)from; return to ? set_err(to->db, SQLITE_ERROR, "sqlite3_transfer_bindings is not served by HDGL-SQL") : SQLITE_MISUSE; }

int sqlite3_stmt_isexplain(sqlite3_stmt *st) { return st ? st->explain : 0; }
int sqlite3_stmt_explain(sqlite3_stmt *st, int mode) { return !st ? SQLITE_MISUSE : mode == st->explain ? SQLITE_OK : set_err(st->db, SQLITE_ERROR, "EXPLAIN mode changes are not served by HDGL-SQL"); }
int sqlite3_stmt_status(sqlite3_stmt *st, int op, int reset) { (void)st; (void)op; (void)reset; return 0; }
int sqlite3_expired(sqlite3_stmt *st) { (void)st; return 0; }

/* ------------------------------------------------ functions of your own */

struct ufn {
    sqlite3 *db; char *name; int nargs; void *app;
    void (*xf)(sqlite3_context *, int, sqlite3_value **);
    void (*destroy)(void *);
    sqlite3_value res;                  /* the last result (its text lives until the next call) */
    struct aux { int arg; void *p; void (*d)(void *); } aux[4]; int naux;
    struct ufn *next;
};
struct sqlite3_context { struct ufn *f; sqlite3_value *out; char *err; int errcode; };

static int ufn_call(void *user, int argc, const hdgl_value *argv, hdgl_value *out, char **err) {
    struct ufn *f = (struct ufn *)user;
    sqlite3_value sa[8], *a = argc <= 8 ? sa : (sqlite3_value *)calloc((size_t)argc, sizeof(sqlite3_value));
    sqlite3_value *pa[8], **pp = argc <= 8 ? pa : (sqlite3_value **)calloc((size_t)argc, sizeof(sqlite3_value *));
    if (!a || !pp) { *err = dups("out of memory"); return HDGL_ERROR; }
    for (int i = 0; i < argc; i++) {
        memset(&a[i], 0, sizeof a[i]);
        switch (argv[i].type) {
        case HDGL_INTEGER: a[i].t = SQLITE_INTEGER; a[i].i = argv[i].i; break;
        case HDGL_FLOAT: a[i].t = SQLITE_FLOAT; a[i].r = argv[i].r; break;
        case HDGL_TEXT: a[i].t = SQLITE_TEXT; a[i].s = (char *)argv[i].s; a[i].n = argv[i].n; break;
        default: a[i].t = SQLITE_NULL; break;
        }
        pp[i] = &a[i];
    }
    val_clear(&f->res);
    f->res.t = SQLITE_NULL;
    sqlite3_context cx; memset(&cx, 0, sizeof cx); cx.f = f; cx.out = &f->res;
    f->xf(&cx, argc, pp);
    for (int i = 0; i < argc; i++) { free(a[i].u16); if (a[i].owns) free(a[i].s); }
    if (a != sa) free(a);
    if (pp != pa) free(pp);
    if (cx.err || cx.errcode) { *err = cx.err ? cx.err : dups(sqlite3_errstr(cx.errcode)); return HDGL_ERROR; }
    memset(out, 0, sizeof *out);
    switch (f->res.t) {
    case SQLITE_INTEGER: out->type = HDGL_INTEGER; out->i = f->res.i; break;
    case SQLITE_FLOAT: out->type = HDGL_FLOAT; out->r = f->res.r; break;
    case SQLITE_TEXT: case SQLITE_BLOB: out->type = HDGL_TEXT; out->s = f->res.s; out->n = f->res.n; break;
    default: out->type = HDGL_NULL; break;
    }
    return HDGL_OK;
}
static void ufn_free(struct ufn *f) {
    for (int i = 0; i < f->naux; i++) if (f->aux[i].d) f->aux[i].d(f->aux[i].p);
    val_clear(&f->res);
    if (f->destroy) f->destroy(f->app);
    free(f->name); free(f);
}

#define NO_AGG "aggregate and window functions of your own are not served by HDGL-SQL (scalar functions are)"
int sqlite3_create_function_v2(sqlite3 *db, const char *name, int n, int enc, void *app,
    void (*f)(sqlite3_context *, int, sqlite3_value **), void (*s)(sqlite3_context *, int, sqlite3_value **),
    void (*fin)(sqlite3_context *), void (*destroy)(void *)) {
    (void)enc;
    if (!db || !db->h || !name) return SQLITE_MISUSE;
    if (s || fin) { if (destroy) destroy(app); return set_err(db, SQLITE_ERROR, NO_AGG); }
    for (struct ufn **pp = &db->ufns; *pp; pp = &(*pp)->next)          /* replace or remove */
        if (!sqlite3_stricmp((*pp)->name, name) && (*pp)->nargs == n) {
            struct ufn *old = *pp; *pp = old->next;
            hdgl_create_function(db->h, name, n, NULL, NULL);
            ufn_free(old); break;
        }
    if (!f) return ok(db);
    struct ufn *u = (struct ufn *)calloc(1, sizeof *u);
    if (!u) { if (destroy) destroy(app); return set_err(db, SQLITE_NOMEM, "out of memory"); }
    u->db = db; u->name = dups(name); u->nargs = n; u->app = app; u->xf = f; u->destroy = destroy;
    if (hdgl_create_function(db->h, name, n, u, ufn_call) != HDGL_OK) { u->destroy = NULL; ufn_free(u); if (destroy) destroy(app); return set_err(db, SQLITE_ERROR, "cannot register function"); }
    u->next = db->ufns; db->ufns = u;
    return ok(db);
}
int sqlite3_create_function(sqlite3 *db, const char *name, int n, int enc, void *app,
    void (*f)(sqlite3_context *, int, sqlite3_value **), void (*s)(sqlite3_context *, int, sqlite3_value **), void (*fin)(sqlite3_context *)) {
    return sqlite3_create_function_v2(db, name, n, enc, app, f, s, fin, NULL);
}
int sqlite3_create_function16(sqlite3 *db, const void *name, int n, int enc, void *app,
    void (*f)(sqlite3_context *, int, sqlite3_value **), void (*s)(sqlite3_context *, int, sqlite3_value **), void (*fin)(sqlite3_context *)) {
    char *u = u16to8(name, -1, native_be(), NULL);
    int rc = sqlite3_create_function_v2(db, u, n, enc, app, f, s, fin, NULL);
    free(u); return rc;
}
int sqlite3_create_window_function(sqlite3 *db, const char *name, int n, int enc, void *app,
    void (*s)(sqlite3_context *, int, sqlite3_value **), void (*fin)(sqlite3_context *), void (*val)(sqlite3_context *),
    void (*inv)(sqlite3_context *, int, sqlite3_value **), void (*destroy)(void *)) {
    (void)name; (void)n; (void)enc; (void)fin; (void)val; (void)inv;
    if (!s) return ok(db);
    if (destroy) destroy(app);
    return set_err(db, SQLITE_ERROR, NO_AGG);
}
int sqlite3_overload_function(sqlite3 *db, const char *name, int n) { (void)name; (void)n; return db ? ok(db) : SQLITE_MISUSE; }

/* collations: HDGL-SQL compares text by bytes (BINARY); others are refused */
int sqlite3_create_collation_v2(sqlite3 *db, const char *name, int enc, void *arg,
    int (*cmp)(void *, int, const void *, int, const void *), void (*destroy)(void *)) {
    (void)name; (void)enc;
    if (!cmp) return ok(db);
    if (destroy) destroy(arg);
    return set_err(db, SQLITE_ERROR, "collations are not served by HDGL-SQL (text compares by bytes)");
}
int sqlite3_create_collation(sqlite3 *db, const char *name, int enc, void *arg, int (*cmp)(void *, int, const void *, int, const void *)) {
    return sqlite3_create_collation_v2(db, name, enc, arg, cmp, NULL);
}
int sqlite3_create_collation16(sqlite3 *db, const void *name, int enc, void *arg, int (*cmp)(void *, int, const void *, int, const void *)) {
    (void)name; return sqlite3_create_collation_v2(db, "", enc, arg, cmp, NULL);
}
int sqlite3_collation_needed(sqlite3 *db, void *arg, void (*cb)(void *, sqlite3 *, int, const char *)) { (void)arg; (void)cb; return db ? ok(db) : SQLITE_MISUSE; }
int sqlite3_collation_needed16(sqlite3 *db, void *arg, void (*cb)(void *, sqlite3 *, int, const void *)) { (void)arg; (void)cb; return db ? ok(db) : SQLITE_MISUSE; }

void *sqlite3_aggregate_context(sqlite3_context *c, int n) { (void)c; (void)n; return NULL; }
int sqlite3_aggregate_count(sqlite3_context *c) { (void)c; return 0; }
void *sqlite3_user_data(sqlite3_context *c) { return c && c->f ? c->f->app : NULL; }
sqlite3 *sqlite3_context_db_handle(sqlite3_context *c) { return c && c->f ? c->f->db : NULL; }
void *sqlite3_get_auxdata(sqlite3_context *c, int arg) {
    if (!c || !c->f) return NULL;
    for (int i = 0; i < c->f->naux; i++) if (c->f->aux[i].arg == arg) return c->f->aux[i].p;
    return NULL;
}
void sqlite3_set_auxdata(sqlite3_context *c, int arg, void *p, void (*d)(void *)) {
    if (!c || !c->f) { if (d) d(p); return; }
    struct ufn *f = c->f;
    for (int i = 0; i < f->naux; i++) if (f->aux[i].arg == arg) { if (f->aux[i].d && f->aux[i].p != p) f->aux[i].d(f->aux[i].p); f->aux[i].p = p; f->aux[i].d = d; return; }
    if (f->naux < 4) { f->aux[f->naux].arg = arg; f->aux[f->naux].p = p; f->aux[f->naux].d = d; f->naux++; }
    else if (d) d(p);
}
static sqlite3_value *res_of(sqlite3_context *c) { if (!c || !c->out) return NULL; val_clear(c->out); return c->out; }
void sqlite3_result_null(sqlite3_context *c) { sqlite3_value *v = res_of(c); if (v) v->t = SQLITE_NULL; }
void sqlite3_result_int64(sqlite3_context *c, sqlite3_int64 x) { sqlite3_value *v = res_of(c); if (v) { v->t = SQLITE_INTEGER; v->i = x; } }
void sqlite3_result_int(sqlite3_context *c, int x) { sqlite3_result_int64(c, x); }
void sqlite3_result_double(sqlite3_context *c, double x) { sqlite3_value *v = res_of(c); if (v) { v->t = SQLITE_FLOAT; v->r = x; } }
void sqlite3_result_text64(sqlite3_context *c, const char *s, sqlite3_uint64 n, void (*d)(void *), unsigned char enc) {
    sqlite3_value *v = res_of(c);
    if (v) {
        if (!s) v->t = SQLITE_NULL;
        else if (enc == SQLITE_UTF8) val_set_text(v, s, (int)n);
        else { int l = 0; char *u = u16to8(s, (int)n, enc == SQLITE_UTF16BE ? 1 : enc == SQLITE_UTF16LE ? 0 : native_be(), &l); v->t = SQLITE_TEXT; v->s = u; v->n = l; v->owns = 1; }
    }
    done_with(s, d);
}
void sqlite3_result_text(sqlite3_context *c, const char *s, int n, void (*d)(void *)) { sqlite3_result_text64(c, s, n < 0 ? (s ? strlen(s) : 0) : (sqlite3_uint64)n, d, SQLITE_UTF8); }
void sqlite3_result_text16(sqlite3_context *c, const void *s, int n, void (*d)(void *)) { sqlite3_result_text64(c, (const char *)s, n < 0 ? (sqlite3_uint64)-1 : (sqlite3_uint64)n, d, SQLITE_UTF16); }
void sqlite3_result_text16le(sqlite3_context *c, const void *s, int n, void (*d)(void *)) { sqlite3_result_text64(c, (const char *)s, n < 0 ? (sqlite3_uint64)-1 : (sqlite3_uint64)n, d, SQLITE_UTF16LE); }
void sqlite3_result_text16be(sqlite3_context *c, const void *s, int n, void (*d)(void *)) { sqlite3_result_text64(c, (const char *)s, n < 0 ? (sqlite3_uint64)-1 : (sqlite3_uint64)n, d, SQLITE_UTF16BE); }
void sqlite3_result_error(sqlite3_context *c, const char *m, int n) {
    if (!c) return;
    free(c->err); c->err = m ? dupn(m, n < 0 ? strlen(m) : (size_t)n) : dups("SQL logic error");
    if (!c->errcode) c->errcode = SQLITE_ERROR;
}
void sqlite3_result_error16(sqlite3_context *c, const void *m, int n) { char *u = u16to8(m, n, native_be(), NULL); sqlite3_result_error(c, u, -1); free(u); }
void sqlite3_result_error_code(sqlite3_context *c, int code) { if (c) { c->errcode = code ? code : SQLITE_ERROR; if (!c->err) c->err = dups(sqlite3_errstr(code)); } }
void sqlite3_result_error_nomem(sqlite3_context *c) { sqlite3_result_error_code(c, SQLITE_NOMEM); }
void sqlite3_result_error_toobig(sqlite3_context *c) { sqlite3_result_error_code(c, SQLITE_TOOBIG); }
#define NO_BLOB "BLOB values are not served by HDGL-SQL (rows are JSON text)"
void sqlite3_result_blob64(sqlite3_context *c, const void *p, sqlite3_uint64 n, void (*d)(void *)) { (void)n; done_with(p, d); sqlite3_result_error(c, NO_BLOB, -1); }
void sqlite3_result_blob(sqlite3_context *c, const void *p, int n, void (*d)(void *)) { sqlite3_result_blob64(c, p, (sqlite3_uint64)(n < 0 ? 0 : n), d); }
void sqlite3_result_zeroblob(sqlite3_context *c, int n) { sqlite3_result_blob64(c, NULL, (sqlite3_uint64)n, NULL); }
int sqlite3_result_zeroblob64(sqlite3_context *c, sqlite3_uint64 n) { sqlite3_result_blob64(c, NULL, n, NULL); return SQLITE_TOOBIG; }
void sqlite3_result_value(sqlite3_context *c, sqlite3_value *x) {
    switch (x ? x->t : SQLITE_NULL) {
    case SQLITE_INTEGER: sqlite3_result_int64(c, x->i); break;
    case SQLITE_FLOAT: sqlite3_result_double(c, x->r); break;
    case SQLITE_TEXT: sqlite3_result_text(c, x->s, x->n, SQLITE_TRANSIENT); break;
    default: sqlite3_result_null(c); break;
    }
}
void sqlite3_result_pointer(sqlite3_context *c, void *p, const char *type, void (*d)(void *)) { (void)type; sqlite3_result_null(c); if (d) d(p); }
void sqlite3_result_subtype(sqlite3_context *c, unsigned int t) { (void)c; (void)t; }

sqlite3_backup *sqlite3_backup_init(sqlite3 *dst, const char *dn, sqlite3 *src, const char *sn) {
    (void)dn; (void)src; (void)sn; set_err(dst, SQLITE_ERROR, "backups are not served by HDGL-SQL (copy the directory)"); return NULL;
}
int sqlite3_backup_step(sqlite3_backup *b, int n) { (void)b; (void)n; return SQLITE_MISUSE; }
int sqlite3_backup_finish(sqlite3_backup *b) { (void)b; return SQLITE_OK; }
int sqlite3_backup_remaining(sqlite3_backup *b) { (void)b; return 0; }
int sqlite3_backup_pagecount(sqlite3_backup *b) { (void)b; return 0; }
int sqlite3_blob_open(sqlite3 *db, const char *d, const char *t, const char *c, sqlite3_int64 row, int flags, sqlite3_blob **b) {
    (void)d; (void)t; (void)c; (void)row; (void)flags; if (b) *b = NULL;
    return set_err(db, SQLITE_ERROR, "BLOB handles are not served by HDGL-SQL");
}
int sqlite3_blob_close(sqlite3_blob *b) { (void)b; return SQLITE_OK; }
int sqlite3_blob_bytes(sqlite3_blob *b) { (void)b; return 0; }
int sqlite3_blob_read(sqlite3_blob *b, void *p, int n, int off) { (void)b; (void)p; (void)n; (void)off; return SQLITE_MISUSE; }
int sqlite3_blob_write(sqlite3_blob *b, const void *p, int n, int off) { (void)b; (void)p; (void)n; (void)off; return SQLITE_MISUSE; }
unsigned char *sqlite3_serialize(sqlite3 *db, const char *schema, sqlite3_int64 *size, unsigned flags) {
    (void)db; (void)schema; (void)flags; if (size) *size = -1; return NULL;
}
int sqlite3_deserialize(sqlite3 *db, const char *schema, unsigned char *data, sqlite3_int64 sz, sqlite3_int64 cap, unsigned flags) {
    (void)schema; (void)data; (void)sz; (void)cap; (void)flags;
    return set_err(db, SQLITE_ERROR, "deserialize is not served by HDGL-SQL");
}

/* ------------------------------------------------- the remaining library calls */

char *sqlite3_temp_directory = NULL;
char *sqlite3_data_directory = NULL;
int sqlite3_enable_shared_cache(int onoff) { (void)onoff; return SQLITE_OK; }
int sqlite3_file_control(sqlite3 *db, const char *name, int op, void *arg) { (void)db; (void)name; (void)op; (void)arg; return SQLITE_NOTFOUND; }

/* sqlite3_mprintf: printf, plus %q (' doubled), %Q ('quoted' or NULL), %w (" doubled), %z (%s, then freed) */
char *sqlite3_vmprintf(const char *fmt, va_list ap) {
    sb o = {0}; sbput(&o, "", 0);
    for (const char *p = fmt; *p;) {
        if (*p != '%') { const char *q = p; while (*q && *q != '%') q++; sbput(&o, p, (size_t)(q - p)); p = q; continue; }
        const char *s = p++;
        if (*p == '%') { sbput(&o, "%", 1); p++; continue; }
        while (*p && strchr("-+ #0!,", *p)) p++;
        if (*p == '*') p++; else while (isdigit((unsigned char)*p)) p++;
        if (*p == '.') { p++; if (*p == '*') p++; else while (isdigit((unsigned char)*p)) p++; }
        int l = 0;                                 /* 1 l, 2 ll, 3 z */
        if (*p == 'l') { l = 1; p++; if (*p == 'l') { l = 2; p++; } } else if (*p == 'h') { p++; if (*p == 'h') p++; } else if (*p == 'z') { l = 3; p++; }
        char conv = *p ? *p++ : 0;
        char spec[64]; size_t sl = (size_t)(p - s); if (sl >= sizeof spec) sl = sizeof spec - 1;
        memcpy(spec, s, sl); spec[sl] = 0;
        for (char *c = spec; *c; c++) if (*c == '!' || *c == ',') *c = ' ';   /* sqlite-only flags */
        int star = 0; for (const char *c = spec; *c; c++) if (*c == '*') star++;
        int w1 = star > 0 ? va_arg(ap, int) : 0, w2 = star > 1 ? va_arg(ap, int) : 0;
        char tmp[512]; int n = 0;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c':
            if (l == 2) { long long v = va_arg(ap, long long); n = star == 2 ? snprintf(tmp, sizeof tmp, spec, w1, w2, v) : star ? snprintf(tmp, sizeof tmp, spec, w1, v) : snprintf(tmp, sizeof tmp, spec, v); }
            else if (l == 1) { long v = va_arg(ap, long); n = star == 2 ? snprintf(tmp, sizeof tmp, spec, w1, w2, v) : star ? snprintf(tmp, sizeof tmp, spec, w1, v) : snprintf(tmp, sizeof tmp, spec, v); }
            else if (l == 3) { size_t v = va_arg(ap, size_t); n = star == 2 ? snprintf(tmp, sizeof tmp, spec, w1, w2, v) : star ? snprintf(tmp, sizeof tmp, spec, w1, v) : snprintf(tmp, sizeof tmp, spec, v); }
            else { int v = va_arg(ap, int); n = star == 2 ? snprintf(tmp, sizeof tmp, spec, w1, w2, v) : star ? snprintf(tmp, sizeof tmp, spec, w1, v) : snprintf(tmp, sizeof tmp, spec, v); }
            sbput(&o, tmp, n < 0 ? 0 : (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1); break;
        case 'f': case 'g': case 'G': case 'e': case 'E': {
            double v = va_arg(ap, double);
            n = star == 2 ? snprintf(tmp, sizeof tmp, spec, w1, w2, v) : star ? snprintf(tmp, sizeof tmp, spec, w1, v) : snprintf(tmp, sizeof tmp, spec, v);
            sbput(&o, tmp, n < 0 ? 0 : (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1); break;
        }
        case 'p': { void *v = va_arg(ap, void *); n = snprintf(tmp, sizeof tmp, "%p", v); sbput(&o, tmp, (size_t)n); break; }
        case 's': case 'z': {
            const char *v = va_arg(ap, const char *);
            if (!v) v = "";
            if (star == 2 || (star == 0 && strchr(spec, '.')) || star == 1) {
                char *buf = NULL; int m = star == 2 ? snprintf(NULL, 0, spec, w1, w2, v) : star ? snprintf(NULL, 0, spec, w1, v) : snprintf(NULL, 0, spec, v);
                buf = (char *)malloc((size_t)m + 1);
                if (buf) { if (star == 2) snprintf(buf, (size_t)m + 1, spec, w1, w2, v); else if (star) snprintf(buf, (size_t)m + 1, spec, w1, v); else snprintf(buf, (size_t)m + 1, spec, v); sbput(&o, buf, (size_t)m); free(buf); }
            } else {
                char *buf; int m = snprintf(NULL, 0, spec, v); buf = (char *)malloc((size_t)m + 1);
                if (buf) { snprintf(buf, (size_t)m + 1, spec, v); sbput(&o, buf, (size_t)m); free(buf); }
            }
            if (conv == 'z') free((void *)v);
            break;
        }
        case 'q': case 'Q': case 'w': {
            const char *v = va_arg(ap, const char *);
            char qc = conv == 'w' ? '"' : '\'';
            if (!v) { sbput(&o, conv == 'Q' ? "NULL" : "(NULL)", conv == 'Q' ? 4 : 6); break; }
            if (conv == 'Q') sbput(&o, "'", 1);
            for (const char *c = v; *c; c++) { sbput(&o, c, 1); if (*c == qc) sbput(&o, c, 1); }
            if (conv == 'Q') sbput(&o, "'", 1);
            break;
        }
        default: sbput(&o, s, (size_t)(p - s)); break;
        }
    }
    return o.s;
}
char *sqlite3_mprintf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); char *r = sqlite3_vmprintf(fmt, ap); va_end(ap); return r; }
char *sqlite3_vsnprintf(int n, char *buf, const char *fmt, va_list ap) {
    if (n <= 0) return buf;
    char *r = sqlite3_vmprintf(fmt, ap);
    size_t l = r ? strlen(r) : 0; if (l >= (size_t)n) l = (size_t)n - 1;
    if (r) memcpy(buf, r, l);
    buf[l] = 0; free(r); return buf;
}
char *sqlite3_snprintf(int n, char *buf, const char *fmt, ...) { va_list ap; va_start(ap, fmt); sqlite3_vsnprintf(n, buf, fmt, ap); va_end(ap); return buf; }

/* ============================================================================
 * The rest of the sqlite3 API: every call the real libsqlite3 exports is here,
 * so any binding links and loads. What HDGL-SQL does not have (virtual tables,
 * BLOB handles, WAL, VFS layers, preupdate data) answers with an error code or
 * an empty value, never with a pretended success that changes data.
 * ============================================================================ */

static sqlite3_uint64 now_ns(void) {
    struct timespec t;
#if defined(_WIN32)
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    t.tv_sec = (time_t)(c.QuadPart / f.QuadPart); t.tv_nsec = (long)((c.QuadPart % f.QuadPart) * 1000000000LL / f.QuadPart);
#else
    clock_gettime(CLOCK_MONOTONIC, &t);
#endif
    return (sqlite3_uint64)t.tv_sec * 1000000000ULL + (sqlite3_uint64)t.tv_nsec;
}

static void ext_db_free(sqlite3 *db) {
    while (db->ufns) { struct ufn *n = db->ufns->next; ufn_free(db->ufns); db->ufns = n; }
    while (db->psets) { struct pset *n = db->psets->next; free(db->psets->name); free(db->psets->val); free(db->psets); db->psets = n; }
    while (db->cdata) { struct cdata *n = db->cdata->next; if (db->cdata->d) db->cdata->d(db->cdata->p); free(db->cdata->name); free(db->cdata); db->cdata = n; }
    free(db->fname); free(db->err16);
}

/* ---------------------------------------------------------------- PRAGMA */

static struct crs *crs_new(int ncol, const char *const *names) {
    struct crs *c = (struct crs *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->ncol = ncol; c->pos = -1;
    c->names = (char **)calloc((size_t)(ncol ? ncol : 1), sizeof(char *));
    for (int i = 0; i < ncol; i++) c->names[i] = dups(names[i]);
    return c;
}
static sqlite3_value *crs_row(struct crs *c) {
    if (c->nrows == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->cells = (sqlite3_value *)realloc(c->cells, sizeof(sqlite3_value) * (size_t)(c->cap * c->ncol));
        if (!c->cells) abort();
    }
    sqlite3_value *r = &c->cells[c->nrows * c->ncol];
    memset(r, 0, sizeof(sqlite3_value) * (size_t)c->ncol);
    for (int i = 0; i < c->ncol; i++) r[i].t = SQLITE_NULL;
    c->nrows++;
    return r;
}
static void cv_int(sqlite3_value *v, sqlite3_int64 i) { v->t = SQLITE_INTEGER; v->i = i; }
static void cv_text(sqlite3_value *v, const char *s) { if (s) val_set_text(v, s, (int)strlen(s)); else v->t = SQLITE_NULL; }

static const char *pset_get(sqlite3 *db, const char *name) {
    for (struct pset *p = db->psets; p; p = p->next) if (!sqlite3_stricmp(p->name, name)) return p->val;
    return NULL;
}
static void pset_put(sqlite3 *db, const char *name, const char *val) {
    for (struct pset *p = db->psets; p; p = p->next) if (!sqlite3_stricmp(p->name, name)) { free(p->val); p->val = dups(val); return; }
    struct pset *p = (struct pset *)calloc(1, sizeof *p);
    if (!p) return;
    p->name = dups(name); p->val = dups(val); p->next = db->psets; db->psets = p;
}
/* user_version / application_id live in the store, signed like any row */
static sqlite3_int64 stored_pragma(sqlite3 *db, const char *name) {
    char k[96]; snprintf(k, sizeof k, "__pragma/%s", name);
    zchg_store_record_t *r = zchg_store_get(hdgl_store(db->h), k);
    if (!r || r->deleted || !r->payload) return 0;
    const char *c = strchr(r->payload, ':');
    return c ? strtoll(c + 1, NULL, 10) : 0;
}
static int store_pragma(sqlite3 *db, const char *name, sqlite3_int64 v) {
    char k[96], j[64];
    snprintf(k, sizeof k, "__pragma/%s", name);
    int n = snprintf(j, sizeof j, "{\"v\":%lld}", (long long)v);
    zchg_store_t *s = hdgl_store(db->h);
    int tx = hdgl_in_batch(db->h);
    if (!tx) zchg_store_batch_begin(s);
    int rc = zchg_store_put(s, k, "__pragma", NULL, j, (size_t)n);
    if (!tx && zchg_store_batch_end(s) != 0) rc = -1;
    return rc == 0 ? SQLITE_OK : SQLITE_IOERR;
}

static int ext_prepare(sqlite3 *db, const char *p, const char *te, sqlite3_stmt **out) {
    if (te - p < 6 || sqlite3_strnicmp(p, "PRAGMA", 6) || isalnum((unsigned char)p[6]) || p[6] == '_') return -1;
    const char *q = skip_ws(p + 6, te);
    char name[64] = {0}, arg[256] = {0}; int has_arg = 0;
    const char *n0 = q; while (q < te && (isalnum((unsigned char)*q) || *q == '_')) q++;
    if (q < te && *q == '.') { q++; n0 = q; while (q < te && (isalnum((unsigned char)*q) || *q == '_')) q++; }   /* schema. */
    size_t nl = (size_t)(q - n0); if (nl >= sizeof name) nl = sizeof name - 1;
    memcpy(name, n0, nl);
    q = skip_ws(q, te);
    if (q < te && (*q == '=' || *q == '(')) {
        int paren = *q == '('; q = skip_ws(q + 1, te);
        const char *a0 = q, *a1 = te;
        if (paren) { a1 = q; while (a1 < te && *a1 != ')') a1++; }
        while (a1 > a0 && isspace((unsigned char)a1[-1])) a1--;
        if (a1 - a0 >= 2 && (*a0 == '\'' || *a0 == '"') && a1[-1] == *a0) { a0++; a1--; }
        size_t al = (size_t)(a1 - a0); if (al >= sizeof arg) al = sizeof arg - 1;
        memcpy(arg, a0, al); has_arg = 1;
    }
    if (!*name) return set_err(db, SQLITE_ERROR, "near \"PRAGMA\": syntax error");
    struct crs *c = NULL;
    int kind = has_arg ? 1 : 0;
#define IS(w) (!sqlite3_stricmp(name, w))
    if (IS("table_info") || IS("table_xinfo")) {
        static const char *nm[] = { "cid", "name", "type", "notnull", "dflt_value", "pk", "hidden" };
        c = crs_new(IS("table_xinfo") ? 7 : 6, nm); kind = 0;
        for (int i = 0; has_arg; i++) {
            const char *cn, *ty, *ref; int nn, pk, hd; char df[256];
            if (hdgl_table_column(db->h, arg, i, &cn, &ty, &nn, &pk, df, sizeof df, &hd, &ref) != 1) break;
            sqlite3_value *r = crs_row(c);
            cv_int(&r[0], i); cv_text(&r[1], cn); cv_text(&r[2], ty); cv_int(&r[3], nn); cv_text(&r[4], hd ? df : NULL); cv_int(&r[5], pk);
            if (c->ncol == 7) cv_int(&r[6], 0);
        }
    } else if (IS("table_list")) {
        static const char *nm[] = { "schema", "name", "type", "ncol", "wr", "strict" };
        c = crs_new(6, nm); kind = 0;
        for (int i = 0; ; i++) {
            const char *t = hdgl_table_name(db->h, i);
            if (!t) break;
            if (has_arg && sqlite3_stricmp(arg, t)) continue;
            int nc = 0; while (hdgl_table_column(db->h, t, nc, NULL, NULL, NULL, NULL, NULL, 0, NULL, NULL) == 1) nc++;
            sqlite3_value *r = crs_row(c);
            cv_text(&r[0], "main"); cv_text(&r[1], t); cv_text(&r[2], "table"); cv_int(&r[3], nc); cv_int(&r[4], 0); cv_int(&r[5], 0);
        }
    } else if (IS("foreign_key_list")) {
        static const char *nm[] = { "id", "seq", "table", "from", "to", "on_update", "on_delete", "match" };
        c = crs_new(8, nm); kind = 0;
        int id = 0;
        for (int i = 0; has_arg; i++) {
            const char *cn, *ref;
            if (hdgl_table_column(db->h, arg, i, &cn, NULL, NULL, NULL, NULL, 0, NULL, &ref) != 1) break;
            if (!ref) continue;
            sqlite3_value *r = crs_row(c);
            cv_int(&r[0], id++); cv_int(&r[1], 0); cv_text(&r[2], ref); cv_text(&r[3], cn); cv_text(&r[4], NULL);
            cv_text(&r[5], "NO ACTION"); cv_text(&r[6], "NO ACTION"); cv_text(&r[7], "NONE");
        }
    } else if (IS("index_list") || IS("index_info") || IS("index_xinfo") || IS("compile_options") || IS("function_list") ||
               IS("module_list") || IS("collation_list") || IS("foreign_key_check")) {
        static const char *nm[] = { "seq", "name" };
        c = crs_new(IS("compile_options") ? 1 : 2, nm); kind = 0;
        if (IS("compile_options")) c->names[0][0] = 0, free(c->names[0]), c->names[0] = dups("compile_options");
    } else if (IS("database_list")) {
        static const char *nm[] = { "seq", "name", "file" };
        c = crs_new(3, nm); kind = 0;
        sqlite3_value *r = crs_row(c); cv_int(&r[0], 0); cv_text(&r[1], "main"); cv_text(&r[2], db->tmp ? "" : db->path);
    } else if (IS("integrity_check") || IS("quick_check")) {
        const char *nm[] = { name };
        c = crs_new(1, nm); kind = 0;
        sqlite3_value *r = crs_row(c); cv_text(&r[0], "ok");    /* the store opened: every statement's sign matched */
    } else if (IS("user_version") || IS("application_id")) {
        const char *nm[] = { name };
        if (has_arg) {
            if (db->ro) return set_err(db, SQLITE_READONLY, "attempt to write a readonly database");
            int rc = store_pragma(db, name, strtoll(arg, NULL, 0));
            if (rc != SQLITE_OK) return set_err(db, rc, "disk I/O error");
            c = crs_new(0, nm);
        } else { c = crs_new(1, nm); sqlite3_value *r = crs_row(c); cv_int(&r[0], stored_pragma(db, name)); }
    } else if (IS("foreign_keys")) {
        const char *nm[] = { name };
        if (has_arg) { db->fk = !sqlite3_stricmp(arg, "on") || !sqlite3_stricmp(arg, "true") || !sqlite3_stricmp(arg, "yes") || atoi(arg) != 0; c = crs_new(0, nm); }
        else { c = crs_new(1, nm); sqlite3_value *r = crs_row(c); cv_int(&r[0], db->fk); }
    } else if (IS("encoding")) {
        const char *nm[] = { name };
        c = crs_new(1, nm); sqlite3_value *r = crs_row(c); cv_text(&r[0], "UTF-8");
    } else if (IS("schema_version") || IS("data_version") || IS("freelist_count") || IS("page_count")) {
        const char *nm[] = { name };
        c = crs_new(1, nm); sqlite3_value *r = crs_row(c);
        cv_int(&r[0], IS("schema_version") || IS("data_version") ? 1 : 0);
    } else {
        /* settings of SQLite's own pager and engine (journal_mode, synchronous,
           cache_size, busy_timeout, ...): HDGL-SQL has no such parts. A setting is
           kept and reported back as given; nothing about the store changes. */
        static const struct { const char *n, *v; } def[] = {
            { "journal_mode", "delete" }, { "synchronous", "2" }, { "cache_size", "-2000" }, { "page_size", "4096" },
            { "busy_timeout", "0" }, { "temp_store", "0" }, { "locking_mode", "normal" }, { "auto_vacuum", "0" },
            { "recursive_triggers", "0" }, { "case_sensitive_like", "0" }, { "mmap_size", "0" }, { "wal_autocheckpoint", "1000" },
            { "secure_delete", "0" }, { "cell_size_check", "0" }, { "legacy_alter_table", "0" }, { "defer_foreign_keys", "0" },
            { "ignore_check_constraints", "0" }, { "query_only", "0" }, { "trusted_schema", "1" }, { "automatic_index", "1" },
            { "max_page_count", "4294967294" }, { "threads", "0" }, { "soft_heap_limit", "0" }, { "hard_heap_limit", "0" },
            { "analysis_limit", "0" }, { "reverse_unordered_selects", "0" }, { "count_changes", "0" }, { "full_column_names", "0" },
            { "short_column_names", "1" }, { "empty_result_callbacks", "0" }, { "checkpoint_fullfsync", "0" }, { "fullfsync", "0" } };
        const char *nm[] = { name };
        const char *cur = pset_get(db, name);
        if (!cur) for (size_t i = 0; i < sizeof def / sizeof def[0]; i++) if (IS(def[i].n)) cur = def[i].v;
        if (has_arg) {
            char low[256]; size_t k = 0; for (; arg[k] && k + 1 < sizeof low; k++) low[k] = (char)tolower((unsigned char)arg[k]); low[k] = 0;
            pset_put(db, name, IS("journal_mode") || IS("locking_mode") ? low : arg);
            cur = pset_get(db, name);
            int echoes = IS("journal_mode") || IS("locking_mode") || IS("busy_timeout") || IS("soft_heap_limit") || IS("hard_heap_limit") ||
                         IS("mmap_size") || IS("max_page_count") || IS("threads") || IS("wal_autocheckpoint") || IS("analysis_limit");
            c = crs_new(echoes ? 1 : 0, nm);
            if (echoes) { sqlite3_value *r = crs_row(c); char *e; long long v = strtoll(cur, &e, 10); if (*e || !*cur) cv_text(&r[0], cur); else cv_int(&r[0], v); }
            kind = 0;
        } else if (cur) {
            c = crs_new(1, nm); sqlite3_value *r = crs_row(c);
            char *e; long long v = strtoll(cur, &e, 10); if (*e || !*cur) cv_text(&r[0], cur); else cv_int(&r[0], v);
        } else c = crs_new(0, nm);          /* an unknown pragma: no rows, no error (as sqlite3) */
    }
#undef IS
    if (!c) return set_err(db, SQLITE_NOMEM, "out of memory");
    sqlite3_stmt *st = (sqlite3_stmt *)calloc(1, sizeof *st);
    if (!st) { crs_free(c); return set_err(db, SQLITE_NOMEM, "out of memory"); }
    st->db = db; st->cr = c; st->sql = dupn(p, (size_t)(te - p)); st->kind = kind;
    st->next = db->stmts; db->stmts = st; db->nstmt++;
    *out = st;
    return ok(db);
}

/* ------------------------------------------------------- UTF-16 entries */

int sqlite3_open16(const void *filename, sqlite3 **db) {
    char *u = u16to8(filename, -1, native_be(), NULL);
    int rc = sqlite3_open(u ? u : "", db);
    free(u); return rc;
}
int sqlite3_prepare16_v3(sqlite3 *db, const void *sql, int nbyte, unsigned flags, sqlite3_stmt **st, const void **tail) {
    int l = 0; char *u = u16to8(sql, nbyte, native_be(), &l);
    if (!u) { if (st) *st = NULL; return db ? set_err(db, SQLITE_NOMEM, "out of memory") : SQLITE_MISUSE; }
    const char *t8 = NULL;
    int rc = sqlite3_prepare_v3(db, u, l, flags, st, &t8);
    if (tail) *tail = (const unsigned char *)sql + 2 * u8units(u, t8 ? (size_t)(t8 - u) : (size_t)l);
    free(u); return rc;
}
int sqlite3_prepare16_v2(sqlite3 *db, const void *sql, int n, sqlite3_stmt **st, const void **tail) { return sqlite3_prepare16_v3(db, sql, n, 0, st, tail); }
int sqlite3_prepare16(sqlite3 *db, const void *sql, int n, sqlite3_stmt **st, const void **tail) { return sqlite3_prepare16_v3(db, sql, n, 0, st, tail); }
const void *sqlite3_errmsg16(sqlite3 *db) {
    static const unsigned short oom[] = { 'o','u','t',' ','o','f',' ','m','e','m','o','r','y',0 };
    if (!db) return oom;
    const char *m = sqlite3_errmsg(db);
    free(db->err16); db->err16 = u8to16(m, strlen(m), native_be(), NULL);
    return db->err16;
}
int sqlite3_complete16(const void *sql) { char *u = u16to8(sql, -1, native_be(), NULL); int r = u ? sqlite3_complete(u) : 0; free(u); return r; }

/* ----------------------------------------------------- hooks and tracing */

void *sqlite3_commit_hook(sqlite3 *db, int (*cb)(void *), void *arg) { if (!db) return NULL; void *o = db->commit_arg; db->commit_cb = cb; db->commit_arg = arg; return o; }
void *sqlite3_rollback_hook(sqlite3 *db, void (*cb)(void *), void *arg) { if (!db) return NULL; void *o = db->rollback_arg; db->rollback_cb = cb; db->rollback_arg = arg; return o; }
/* kept; HDGL-SQL does not report each changed row, so it is not called */
void *sqlite3_update_hook(sqlite3 *db, void (*cb)(void *, int, const char *, const char *, sqlite3_int64), void *arg) { if (!db) return NULL; void *o = db->update_arg; db->update_cb = cb; db->update_arg = arg; return o; }
void *sqlite3_wal_hook(sqlite3 *db, int (*cb)(void *, sqlite3 *, const char *, int), void *arg) { if (!db) return NULL; void *o = db->wal_arg; db->wal_cb = (void (*)(void))cb; db->wal_arg = arg; return o; }   /* no WAL: never called */
void *sqlite3_trace(sqlite3 *db, void (*cb)(void *, const char *), void *arg) { if (!db) return NULL; void *o = db->trace_arg; db->trace_cb = cb; db->trace_arg = arg; return o; }
void *sqlite3_profile(sqlite3 *db, void (*cb)(void *, const char *, sqlite3_uint64), void *arg) { if (!db) return NULL; void *o = db->prof_arg; db->prof_cb = cb; db->prof_arg = arg; return o; }
void *sqlite3_preupdate_hook(sqlite3 *db, void (*cb)(void *, sqlite3 *, int, const char *, const char *, sqlite3_int64, sqlite3_int64), void *arg) { (void)db; (void)cb; (void)arg; return NULL; }
int sqlite3_preupdate_old(sqlite3 *db, int i, sqlite3_value **v) { (void)i; if (v) *v = NULL; return db ? set_err(db, SQLITE_MISUSE, "no preupdate data") : SQLITE_MISUSE; }
int sqlite3_preupdate_new(sqlite3 *db, int i, sqlite3_value **v) { (void)i; if (v) *v = NULL; return db ? set_err(db, SQLITE_MISUSE, "no preupdate data") : SQLITE_MISUSE; }
int sqlite3_preupdate_count(sqlite3 *db) { (void)db; return 0; }
int sqlite3_preupdate_depth(sqlite3 *db) { (void)db; return 0; }
int sqlite3_preupdate_blobwrite(sqlite3 *db) { (void)db; return -1; }
int sqlite3_unlock_notify(sqlite3 *db, void (*cb)(void **, int), void *arg) { (void)db; if (cb) { void *a[1] = { arg }; cb(a, 1); } return SQLITE_OK; }   /* nothing blocks: called at once */

/* ------------------------------------------------- connection odds and ends */

const char *sqlite3_db_name(sqlite3 *db, int n) { (void)db; return n == 0 ? "main" : n == 1 ? "temp" : NULL; }
int sqlite3_db_cacheflush(sqlite3 *db) { if (!db || !db->h) return SQLITE_MISUSE; zchg_store_flush(hdgl_store(db->h)); return SQLITE_OK; }
int sqlite3_db_release_memory(sqlite3 *db) { (void)db; return SQLITE_OK; }
int sqlite3_db_status(sqlite3 *db, int op, int *cur, int *hi, int reset) { (void)op; (void)reset; if (cur) *cur = 0; if (hi) *hi = 0; return db ? SQLITE_OK : SQLITE_MISUSE; }
void sqlite3_set_last_insert_rowid(sqlite3 *db, sqlite3_int64 v) { if (db && db->h) hdgl_set_last_rowid(db->h, v); }
int sqlite3_error_offset(sqlite3 *db) { (void)db; return -1; }
int sqlite3_system_errno(sqlite3 *db) { (void)db; return 0; }
int sqlite3_is_interrupted(sqlite3 *db) { (void)db; return 0; }
int sqlite3_wal_autocheckpoint(sqlite3 *db, int n) { (void)n; return db ? SQLITE_OK : SQLITE_MISUSE; }
int sqlite3_wal_checkpoint_v2(sqlite3 *db, const char *name, int mode, int *log, int *ckpt) { (void)name; (void)mode; if (log) *log = 0; if (ckpt) *ckpt = 0; return db ? SQLITE_OK : SQLITE_MISUSE; }   /* no WAL: nothing to move */
int sqlite3_wal_checkpoint(sqlite3 *db, const char *name) { return sqlite3_wal_checkpoint_v2(db, name, 0, NULL, NULL); }
int sqlite3_autovacuum_pages(sqlite3 *db, unsigned int (*cb)(void *, const char *, unsigned, unsigned, unsigned), void *arg, void (*d)(void *)) { (void)cb; if (d) d(arg); return db ? SQLITE_OK : SQLITE_MISUSE; }   /* never vacuums */
void *sqlite3_get_clientdata(sqlite3 *db, const char *name) {
    for (struct cdata *c = db ? db->cdata : NULL; c; c = c->next) if (!strcmp(c->name, name)) return c->p;
    return NULL;
}
int sqlite3_set_clientdata(sqlite3 *db, const char *name, void *p, void (*d)(void *)) {
    if (!db || !name) { if (d) d(p); return SQLITE_MISUSE; }
    for (struct cdata **pp = &db->cdata; *pp; pp = &(*pp)->next)
        if (!strcmp((*pp)->name, name)) {
            struct cdata *c = *pp;
            if (c->d) c->d(c->p);
            if (!p) { *pp = c->next; free(c->name); free(c); return SQLITE_OK; }
            c->p = p; c->d = d; return SQLITE_OK;
        }
    if (!p) return SQLITE_OK;
    struct cdata *c = (struct cdata *)calloc(1, sizeof *c);
    if (!c) { if (d) d(p); return SQLITE_NOMEM; }
    c->name = dups(name); c->p = p; c->d = d; c->next = db->cdata; db->cdata = c;
    return SQLITE_OK;
}
int sqlite3_table_column_metadata(sqlite3 *db, const char *dbname, const char *table, const char *column,
                                  const char **type, const char **coll, int *notnull, int *pk, int *autoinc) {
    (void)dbname;
    if (!db || !db->h || !table) return SQLITE_MISUSE;
    if (!column) { if (hdgl_table_column(db->h, table, 0, NULL, NULL, NULL, NULL, NULL, 0, NULL, NULL) < 0) return set_err(db, SQLITE_ERROR, "no such table"); return ok(db); }
    for (int i = 0; ; i++) {
        const char *cn, *ty; int nn, k;
        int r = hdgl_table_column(db->h, table, i, &cn, &ty, &nn, &k, NULL, 0, NULL, NULL);
        if (r < 0) { char m[300]; snprintf(m, sizeof m, "no such table: %s", table); return set_err(db, SQLITE_ERROR, m); }
        if (r == 0) break;
        if (sqlite3_stricmp(cn, column)) continue;
        if (type) *type = ty && *ty ? ty : NULL;
        if (coll) *coll = "BINARY";
        if (notnull) *notnull = nn;
        if (pk) *pk = k;
        if (autoinc) *autoinc = 0;
        return ok(db);
    }
    char m[300]; snprintf(m, sizeof m, "no such table column: %s.%s", table, column);
    return set_err(db, SQLITE_ERROR, m);
}

/* the table form of sqlite3_exec: names, then rows; [-1] holds the slot count */
typedef struct { char **a; int n, cap, ncol, rows; int err; } gtab;
static int gt_put(gtab *g, const char *s) {
    if (g->n == g->cap) { g->cap = g->cap * 2 + 16; char **x = (char **)realloc(g->a, sizeof(char *) * (size_t)g->cap); if (!x) return 1; g->a = x; }
    g->a[g->n++] = s ? dups(s) : NULL; return 0;
}
static int gt_cb(void *u, int nc, char **v, char **names) {
    gtab *g = (gtab *)u;
    if (g->n == 1) { g->ncol = nc; for (int i = 0; i < nc; i++) if (gt_put(g, names[i])) return 1; }
    else if (nc != g->ncol) return 1;
    for (int i = 0; i < nc; i++) if (gt_put(g, v[i])) return 1;
    g->rows++; return 0;
}
int sqlite3_get_table(sqlite3 *db, const char *sql, char ***res, int *nrow, int *ncol, char **errmsg) {
    gtab g; memset(&g, 0, sizeof g);
    if (res) *res = NULL;
    if (nrow) *nrow = 0;
    if (ncol) *ncol = 0;
    gt_put(&g, NULL);                                   /* slot 0: the count */
    int rc = sqlite3_exec(db, sql, gt_cb, &g, errmsg);
    g.a[0] = (char *)(intptr_t)g.n;
    if (rc != SQLITE_OK) { for (int i = 1; i < g.n; i++) free(g.a[i]); free(g.a); return rc; }
    if (res) *res = g.a + 1; else { for (int i = 1; i < g.n; i++) free(g.a[i]); free(g.a); }
    if (nrow) *nrow = g.rows;
    if (ncol) *ncol = g.ncol;
    return SQLITE_OK;
}
void sqlite3_free_table(char **res) {
    if (!res) return;
    char **a = res - 1; int n = (int)(intptr_t)a[0];
    for (int i = 1; i < n; i++) free(a[i]);
    free(a);
}

/* ------------------------------------------------------------- filenames */

static const char *uri_next(const char *p) { return p + strlen(p) + 1; }
const char *sqlite3_uri_parameter(const char *f, const char *key) {
    if (!f || !key) return NULL;
    for (const char *p = uri_next(f); *p; p = uri_next(uri_next(p))) if (!strcmp(p, key)) return uri_next(p);
    return NULL;
}
const char *sqlite3_uri_key(const char *f, int n) {
    if (!f || n < 0) return NULL;
    const char *p = uri_next(f);
    for (; *p && n > 0; n--) p = uri_next(uri_next(p));
    return *p ? p : NULL;
}
int sqlite3_uri_boolean(const char *f, const char *key, int dflt) {
    const char *v = sqlite3_uri_parameter(f, key);
    if (!v) return dflt != 0;
    if (!sqlite3_stricmp(v, "yes") || !sqlite3_stricmp(v, "true") || !sqlite3_stricmp(v, "on")) return 1;
    if (!sqlite3_stricmp(v, "no") || !sqlite3_stricmp(v, "false") || !sqlite3_stricmp(v, "off")) return 0;
    return atoi(v) != 0;
}
sqlite3_int64 sqlite3_uri_int64(const char *f, const char *key, sqlite3_int64 dflt) {
    const char *v = sqlite3_uri_parameter(f, key); char *e;
    if (!v) return dflt;
    long long x = strtoll(v, &e, 10); return *e ? dflt : x;
}
const char *sqlite3_filename_database(const char *f) { return f; }
const char *sqlite3_filename_journal(const char *f) { (void)f; return NULL; }   /* no journal file */
const char *sqlite3_filename_wal(const char *f) { (void)f; return NULL; }       /* no WAL file */
const char *sqlite3_create_filename(const char *db, const char *journal, const char *wal, int n, const char **params) {
    (void)journal; (void)wal;
    sb o = {0}; sbput(&o, "", 0);
    sbput(&o, db ? db : "", db ? strlen(db) : 0); sbput(&o, "", 1);
    for (int i = 0; i < 2 * n && params; i++) { sbput(&o, params[i], strlen(params[i])); sbput(&o, "", 1); }
    sbput(&o, "", 1); sbput(&o, "", 1);
    return o.s;
}
void sqlite3_free_filename(const char *f) { free((void *)f); }
void *sqlite3_database_file_object(const char *f) { (void)f; return NULL; }

/* ------------------------------------------------ the library, the rest */

const char sqlite3_version[] = SQLITE_VERSION;
int sqlite3_config(int op, ...) { (void)op; return SQLITE_OK; }        /* threading / memory / logging setups: accepted */
int sqlite3_os_init(void) { return SQLITE_OK; }
int sqlite3_os_end(void) { return SQLITE_OK; }
int sqlite3_release_memory(int n) { (void)n; return 0; }
void sqlite3_thread_cleanup(void) { }
int sqlite3_global_recover(void) { return SQLITE_OK; }
int sqlite3_memory_alarm(void (*cb)(void *, sqlite3_int64, int), void *arg, sqlite3_int64 n) { (void)cb; (void)arg; (void)n; return SQLITE_OK; }
sqlite3_int64 sqlite3_memory_used(void) { return 0; }
sqlite3_int64 sqlite3_memory_highwater(int reset) { (void)reset; return 0; }
sqlite3_int64 sqlite3_soft_heap_limit64(sqlite3_int64 n) { (void)n; return 0; }
sqlite3_int64 sqlite3_hard_heap_limit64(sqlite3_int64 n) { (void)n; return 0; }
void sqlite3_soft_heap_limit(int n) { (void)n; }
int sqlite3_status64(int op, sqlite3_int64 *cur, sqlite3_int64 *hi, int reset) { (void)op; (void)reset; if (cur) *cur = 0; if (hi) *hi = 0; return SQLITE_OK; }
int sqlite3_status(int op, int *cur, int *hi, int reset) { (void)op; (void)reset; if (cur) *cur = 0; if (hi) *hi = 0; return SQLITE_OK; }
sqlite3_uint64 sqlite3_msize(void *p) {
    if (!p) return 0;
#if defined(_WIN32)
    return (sqlite3_uint64)_msize(p);
#elif defined(__GLIBC__)
    extern size_t malloc_usable_size(void *); return (sqlite3_uint64)malloc_usable_size(p);
#else
    return 0;
#endif
}
static const char *const compile_opts[] = { "HDGL_SQL", "THREADSAFE=2", NULL };
const char *sqlite3_compileoption_get(int n) { return n >= 0 && n < 2 ? compile_opts[n] : NULL; }
int sqlite3_compileoption_used(const char *name) {
    if (!name) return 0;
    if (!sqlite3_strnicmp(name, "SQLITE_", 7)) name += 7;
    for (int i = 0; compile_opts[i]; i++) if (!sqlite3_stricmp(name, compile_opts[i]) || (!sqlite3_strnicmp(name, compile_opts[i], (int)strlen(name)) && compile_opts[i][strlen(name)] == '=')) return 1;
    return 0;
}
int sqlite3_test_control(int op, ...) { (void)op; return 0; }
int sqlite3_auto_extension(void (*x)(void)) { (void)x; return SQLITE_ERROR; }      /* extensions are not served */
int sqlite3_cancel_auto_extension(void (*x)(void)) { (void)x; return 0; }
void sqlite3_reset_auto_extension(void) { }
void sqlite3_log(int code, const char *fmt, ...) { (void)code; (void)fmt; }
#if defined(_WIN32)
int sqlite3_win32_set_directory(unsigned long type, void *dir) {
    char **slot = type == 1 ? &sqlite3_data_directory : type == 2 ? &sqlite3_temp_directory : NULL;
    if (!slot) return SQLITE_ERROR;
    free(*slot); *slot = dir ? dups((const char *)dir) : NULL; return SQLITE_OK;
}
int sqlite3_win32_set_directory8(unsigned long type, const char *dir) { return sqlite3_win32_set_directory(type, (void *)dir); }
int sqlite3_win32_set_directory16(unsigned long type, const void *dir) { char *u = u16to8(dir, -1, 0, NULL); int r = sqlite3_win32_set_directory(type, u); free(u); return r; }
#endif

/* randomness from the phi ladder (SCALE_PHI and the add-rotate-xor fold) */
static uint64_t rl_a, rl_b; static int rl_on;
static uint64_t rl_rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
void sqlite3_randomness(int n, void *p) {
    if (!rl_on) { rl_a = now_ns() ^ (uint64_t)(uintptr_t)&rl_a; rl_b = (uint64_t)time(NULL) ^ (uint64_t)(uintptr_t)p; rl_on = 1; }
    unsigned char *o = (unsigned char *)p;
    while (n > 0) {
        uint64_t t = rl_a + rl_b; rl_b = rl_a; rl_a = t;           /* SCALE_PHI */
        rl_b ^= rl_rotl(rl_a, 21); rl_a += rl_rotl(rl_b, 13) + 0x9E3779B97F4A7C15ULL; rl_b ^= rl_rotl(rl_a, 34); rl_a += rl_b;
        for (int k = 0; k < 8 && n > 0; k++, n--) *o++ = (unsigned char)(rl_a >> (8 * k));
    }
}

/* mutexes: real ones (the library itself runs one connection per thread) */
#if defined(_WIN32)
struct sqlite3_mutex { CRITICAL_SECTION cs; int stat; };
#else
#include <pthread.h>
struct sqlite3_mutex { pthread_mutex_t m; int stat; };
#endif
static sqlite3_mutex static_mx[12];
static int static_on[12];
sqlite3_mutex *sqlite3_mutex_alloc(int type) {
    sqlite3_mutex *m;
    if (type >= 2 && type < 14) { m = &static_mx[type - 2]; if (static_on[type - 2]) return m; static_on[type - 2] = 1; m->stat = 1; }
    else { m = (sqlite3_mutex *)calloc(1, sizeof *m); if (!m) return NULL; }
#if defined(_WIN32)
    InitializeCriticalSection(&m->cs);
#else
    pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    if (type == 1 || type >= 2) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->m, &a); pthread_mutexattr_destroy(&a);
#endif
    return m;
}
void sqlite3_mutex_free(sqlite3_mutex *m) {
    if (!m || m->stat) return;
#if defined(_WIN32)
    DeleteCriticalSection(&m->cs);
#else
    pthread_mutex_destroy(&m->m);
#endif
    free(m);
}
#if defined(_WIN32)
void sqlite3_mutex_enter(sqlite3_mutex *m) { if (m) EnterCriticalSection(&m->cs); }
int sqlite3_mutex_try(sqlite3_mutex *m) { return !m || TryEnterCriticalSection(&m->cs) ? SQLITE_OK : SQLITE_BUSY; }
void sqlite3_mutex_leave(sqlite3_mutex *m) { if (m) LeaveCriticalSection(&m->cs); }
#else
void sqlite3_mutex_enter(sqlite3_mutex *m) { if (m) pthread_mutex_lock(&m->m); }
int sqlite3_mutex_try(sqlite3_mutex *m) { return !m || pthread_mutex_trylock(&m->m) == 0 ? SQLITE_OK : SQLITE_BUSY; }
void sqlite3_mutex_leave(sqlite3_mutex *m) { if (m) pthread_mutex_unlock(&m->m); }
#endif
sqlite3_mutex *sqlite3_db_mutex(sqlite3 *db) { (void)db; return NULL; }   /* one connection per thread: none to take */

/* dynamic strings */
struct sqlite3_str { sb b; int err; };
sqlite3_str *sqlite3_str_new(sqlite3 *db) { (void)db; sqlite3_str *s = (sqlite3_str *)calloc(1, sizeof *s); if (s) sbput(&s->b, "", 0); return s; }
void sqlite3_str_vappendf(sqlite3_str *s, const char *fmt, va_list ap) { if (!s) return; char *t = sqlite3_vmprintf(fmt, ap); if (t) { sbput(&s->b, t, strlen(t)); free(t); } else s->err = SQLITE_NOMEM; }
void sqlite3_str_appendf(sqlite3_str *s, const char *fmt, ...) { va_list ap; va_start(ap, fmt); sqlite3_str_vappendf(s, fmt, ap); va_end(ap); }
void sqlite3_str_append(sqlite3_str *s, const char *z, int n) { if (s && z && n > 0) sbput(&s->b, z, (size_t)n); }
void sqlite3_str_appendall(sqlite3_str *s, const char *z) { if (s && z) sbput(&s->b, z, strlen(z)); }
void sqlite3_str_appendchar(sqlite3_str *s, int n, char c) { for (; s && n > 0; n--) sbput(&s->b, &c, 1); }
void sqlite3_str_reset(sqlite3_str *s) { if (s) { s->b.n = 0; if (s->b.s) s->b.s[0] = 0; } }
char *sqlite3_str_finish(sqlite3_str *s) { if (!s) return NULL; char *r = s->b.n ? s->b.s : (free(s->b.s), (char *)NULL); free(s); return r; }
int sqlite3_str_errcode(sqlite3_str *s) { return s ? s->err : SQLITE_NOMEM; }
int sqlite3_str_length(sqlite3_str *s) { return s ? (int)s->b.n : 0; }
char *sqlite3_str_value(sqlite3_str *s) { return s && s->b.n ? s->b.s : NULL; }

/* GLOB and LIKE matching, as sqlite3 defines them (0 = match) */
static int glob_m(const unsigned char *p, const unsigned char *s) {
    for (; *p; p++, s++) {
        if (*p == '*') { while (*p == '*') p++; if (!*p) return 1; for (; *s; s++) if (glob_m(p, s)) return 1; return 0; }
        if (!*s) return 0;
        if (*p == '?') continue;
        if (*p == '[') {
            const unsigned char *q = p + 1; int neg = 0, hit = 0;
            if (*q == '^') { neg = 1; q++; }
            if (*q == ']') { hit |= *s == ']'; q++; }
            for (; *q && *q != ']'; q++) {
                if (q[1] == '-' && q[2] && q[2] != ']') { if (*s >= *q && *s <= q[2]) hit = 1; q += 2; }
                else if (*q == *s) hit = 1;
            }
            if (!*q || hit == neg) return 0;
            p = q; continue;
        }
        if (*p != *s) return 0;
    }
    return !*s;
}
int sqlite3_strglob(const char *pat, const char *s) { return pat && s && glob_m((const unsigned char *)pat, (const unsigned char *)s) ? 0 : 1; }
static int like_m(const unsigned char *p, const unsigned char *s, unsigned esc) {
    for (; *p; p++, s++) {
        if (esc && *p == esc && p[1]) { p++; if (tolower(*p) != tolower(*s) || !*s) return 0; continue; }
        if (*p == '%') { while (*p == '%') p++; if (!*p) return 1; for (; *s; s++) if (like_m(p, s, esc)) return 1; return like_m(p, s, esc); }
        if (!*s) return 0;
        if (*p == '_') continue;
        if (tolower(*p) != tolower(*s)) return 0;
    }
    return !*s;
}
int sqlite3_strlike(const char *pat, const char *s, unsigned int esc) { return pat && s && like_m((const unsigned char *)pat, (const unsigned char *)s, esc) ? 0 : 1; }

/* the words HDGL-SQL's dialect keeps (quote them to use them as names) */
static const char *const kw_list[] = {
 "ABORT","ACTION","ADD","AFTER","ALL","ALTER","ALWAYS","ANALYZE","AND","AS","ASC","ATTACH","AUTOINCREMENT","BEFORE","BEGIN",
 "BETWEEN","BY","CASCADE","CASE","CAST","CHECK","COLLATE","COLUMN","COMMIT","CONFLICT","CONSTRAINT","CREATE","CROSS","CURRENT",
 "CURRENT_DATE","CURRENT_TIME","CURRENT_TIMESTAMP","DATABASE","DEFAULT","DEFERRABLE","DEFERRED","DELETE","DESC","DETACH",
 "DISTINCT","DO","DROP","EACH","ELSE","END","ESCAPE","EXCEPT","EXCLUDE","EXCLUSIVE","EXISTS","EXPLAIN","FAIL","FILTER","FIRST",
 "FOLLOWING","FOR","FOREIGN","FROM","FULL","GENERATED","GLOB","GROUP","GROUPS","HAVING","HISTORY","IF","IGNORE","IMMEDIATE","IN",
 "INDEX","INDEXED","INITIALLY","INNER","INSERT","INSTEAD","INTERSECT","INTO","IS","ISNULL","JOIN","KEY","LAST","LEFT","LIKE",
 "LIMIT","MATCH","MATERIALIZED","NATURAL","NO","NOT","NOTHING","NOTNULL","NULL","NULLS","OF","OFFSET","ON","OR","ORDER","OTHERS",
 "OUTER","OVER","PARTITION","PLAN","PRAGMA","PRECEDING","PRIMARY","QUERY","RAISE","RANGE","RECURSIVE","REFERENCES","REGEXP",
 "REINDEX","RELEASE","RENAME","REPLACE","RESTRICT","RETURNING","RIGHT","ROLLBACK","ROW","ROWS","SAVEPOINT","SELECT","SET",
 "TABLE","TEMP","TEMPORARY","THEN","TIES","TO","TRANSACTION","TRIGGER","UNBOUNDED","UNION","UNIQUE","UPDATE","USING","VACUUM",
 "VALUES","VIEW","VIRTUAL","WHEN","WHERE","WINDOW","WITH","WITHOUT" };
int sqlite3_keyword_count(void) { return (int)(sizeof kw_list / sizeof kw_list[0]); }
int sqlite3_keyword_name(int i, const char **name, int *len) {
    if (i < 0 || i >= sqlite3_keyword_count()) return SQLITE_ERROR;
    if (name) *name = kw_list[i];
    if (len) *len = (int)strlen(kw_list[i]);
    return SQLITE_OK;
}
int sqlite3_keyword_check(const char *s, int n) {
    for (int i = 0; i < sqlite3_keyword_count(); i++) if ((int)strlen(kw_list[i]) == n && !sqlite3_strnicmp(s, kw_list[i], n)) return 1;
    return 0;
}

/* virtual tables, VFS layers, R-Trees: not in HDGL-SQL */
#define NO_VT "virtual tables are not served by HDGL-SQL"
int sqlite3_create_module(sqlite3 *db, const char *name, const sqlite3_module *m, void *aux) { (void)name; (void)m; (void)aux; return db ? set_err(db, SQLITE_ERROR, NO_VT) : SQLITE_MISUSE; }
int sqlite3_create_module_v2(sqlite3 *db, const char *name, const sqlite3_module *m, void *aux, void (*d)(void *)) { (void)name; (void)m; if (d) d(aux); return db ? set_err(db, SQLITE_ERROR, NO_VT) : SQLITE_MISUSE; }
int sqlite3_drop_modules(sqlite3 *db, const char **keep) { (void)keep; return db ? SQLITE_OK : SQLITE_MISUSE; }
int sqlite3_declare_vtab(sqlite3 *db, const char *sql) { (void)sql; return db ? set_err(db, SQLITE_MISUSE, NO_VT) : SQLITE_MISUSE; }
int sqlite3_vtab_config(sqlite3 *db, int op, ...) { (void)op; return db ? SQLITE_MISUSE : SQLITE_MISUSE; }
int sqlite3_vtab_on_conflict(sqlite3 *db) { (void)db; return 4; }
int sqlite3_vtab_nochange(sqlite3_context *c) { (void)c; return 0; }
const char *sqlite3_vtab_collation(sqlite3_index_info *info, int i) { (void)info; (void)i; return "BINARY"; }
int sqlite3_vtab_distinct(sqlite3_index_info *info) { (void)info; return 0; }
int sqlite3_vtab_in(sqlite3_index_info *info, int i, int h) { (void)info; (void)i; (void)h; return 0; }
int sqlite3_vtab_in_first(sqlite3_value *v, sqlite3_value **out) { (void)v; if (out) *out = NULL; return SQLITE_MISUSE; }
int sqlite3_vtab_in_next(sqlite3_value *v, sqlite3_value **out) { (void)v; if (out) *out = NULL; return SQLITE_MISUSE; }
int sqlite3_vtab_rhs_value(sqlite3_index_info *info, int i, sqlite3_value **out) { (void)info; (void)i; if (out) *out = NULL; return SQLITE_NOTFOUND; }
sqlite3_vfs *sqlite3_vfs_find(const char *name) { (void)name; return NULL; }
int sqlite3_vfs_register(sqlite3_vfs *vfs, int dflt) { (void)vfs; (void)dflt; return SQLITE_ERROR; }
int sqlite3_vfs_unregister(sqlite3_vfs *vfs) { (void)vfs; return SQLITE_OK; }
int sqlite3_rtree_geometry_callback(sqlite3 *db, const char *n, int (*cb)(void *, int, double *, int *), void *ctx) { (void)n; (void)cb; (void)ctx; return db ? set_err(db, SQLITE_ERROR, NO_VT) : SQLITE_MISUSE; }
int sqlite3_rtree_query_callback(sqlite3 *db, const char *n, int (*cb)(void *), void *ctx, void (*d)(void *)) { (void)n; (void)cb; if (d) d(ctx); return db ? set_err(db, SQLITE_ERROR, NO_VT) : SQLITE_MISUSE; }
int sqlite3_blob_reopen(sqlite3_blob *b, sqlite3_int64 row) { (void)b; (void)row; return SQLITE_MISUSE; }
