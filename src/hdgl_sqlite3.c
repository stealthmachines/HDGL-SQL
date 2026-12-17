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
};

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
    return db->err;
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
    free(key);
    db->path = path;
    db->ro = (flags & SQLITE_OPEN_READONLY) != 0;
    if (zchg_store_seal_state(hdgl_store(db->h)) != 1) {
        hdgl_close(db->h); db->h = NULL;
        return set_err(db, SQLITE_NOTADB, "file is not a database (its seal does not match this key)");
    }
    return ok(db);
}
int sqlite3_open(const char *filename, sqlite3 **db) { return sqlite3_open_v2(filename, db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL); }

static void db_free(sqlite3 *db) {
    if (db->tcb && (db->tmask & SQLITE_TRACE_CLOSE)) db->tcb(SQLITE_TRACE_CLOSE, db->tctx, db, NULL);
    if (db->h && hdgl_in_batch(db->h)) hdgl_exec(db->h, "ROLLBACK", NULL, NULL, NULL);   /* as sqlite3: uncommitted work is undone at close */
    if (db->h) hdgl_close(db->h);
    if (db->tmp && db->path) remove_dir(db->path);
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
int sqlite3_extended_result_codes(sqlite3 *db, int onoff) { (void)db; (void)onoff; return SQLITE_OK; }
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
int sqlite3_db_config(sqlite3 *db, int op, ...) { (void)op; return set_err(db, SQLITE_ERROR, "sqlite3_db_config is not served by HDGL-SQL"); }
const char *sqlite3_db_filename(sqlite3 *db, const char *name) { (void)name; return db && !db->tmp ? db->path : ""; }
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
    st->next = db->stmts; db->stmts = st; db->nstmt++;
    *out = st;
    return ok(db);
}
int sqlite3_prepare_v2(sqlite3 *db, const char *sql, int nbyte, sqlite3_stmt **st, const char **tail) { return sqlite3_prepare_v3(db, sql, nbyte, 0, st, tail); }
int sqlite3_prepare(sqlite3 *db, const char *sql, int nbyte, sqlite3_stmt **st, const char **tail) { return sqlite3_prepare_v3(db, sql, nbyte, 0, st, tail); }

int sqlite3_step(sqlite3_stmt *st) {
    if (!st) return SQLITE_MISUSE;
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
    hdgl_reset(st->h);
    st->last = 0;
    return was == SQLITE_ROW || was == SQLITE_DONE || was == 0 ? SQLITE_OK : (was & 0xff);
}
int sqlite3_finalize(sqlite3_stmt *st) {
    if (!st) return SQLITE_OK;
    sqlite3 *db = st->db;
    int was = st->last;
    for (sqlite3_stmt **pp = &db->stmts; *pp; pp = &(*pp)->next) if (*pp == st) { *pp = st->next; break; }
    hdgl_finalize(st->h);
    for (int i = 0; i < st->npar; i++) free(st->pname ? st->pname[i] : NULL);
    free(st->pname); free(st->sql); free(st);
    db->nstmt--;
    if (db->closing && !db->nstmt) { db_free(db); return SQLITE_OK; }
    return was == SQLITE_ROW || was == SQLITE_DONE || was == 0 ? SQLITE_OK : (was & 0xff);
}
int sqlite3_clear_bindings(sqlite3_stmt *st) { if (st) for (int i = 1; i <= st->npar; i++) hdgl_bind_null(st->h, i); return SQLITE_OK; }
const char *sqlite3_sql(sqlite3_stmt *st) { return st ? st->sql : NULL; }
char *sqlite3_expanded_sql(sqlite3_stmt *st) { return st ? dups(st->sql) : NULL; }
sqlite3 *sqlite3_db_handle(sqlite3_stmt *st) { return st ? st->db : NULL; }
int sqlite3_stmt_readonly(sqlite3_stmt *st) { return st ? st->kind == 0 : 1; }
int sqlite3_stmt_busy(sqlite3_stmt *st) { return st && st->last == SQLITE_ROW; }
int sqlite3_data_count(sqlite3_stmt *st) { return st && st->last == SQLITE_ROW ? hdgl_column_count(st->h) : 0; }

int sqlite3_bind_parameter_count(sqlite3_stmt *st) { return st ? st->npar : 0; }
const char *sqlite3_bind_parameter_name(sqlite3_stmt *st, int i) { return st && i >= 1 && i <= st->npar && st->pname ? st->pname[i - 1] : NULL; }
int sqlite3_bind_parameter_index(sqlite3_stmt *st, const char *name) {
    if (!st || !name || !st->pname) return 0;
    for (int i = 0; i < st->npar; i++) if (st->pname[i] && !strcmp(st->pname[i], name)) return i + 1;
    return 0;
}
static int bind_rc(sqlite3_stmt *st, int i, int rc) {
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

int sqlite3_column_count(sqlite3_stmt *st) { return st ? hdgl_column_count(st->h) : 0; }
const char *sqlite3_column_name(sqlite3_stmt *st, int i) { return st ? hdgl_column_name(st->h, i) : NULL; }
const char *sqlite3_column_decltype(sqlite3_stmt *st, int i) { (void)st; (void)i; return NULL; }
int sqlite3_column_type(sqlite3_stmt *st, int i) { return st ? hdgl_column_type(st->h, i) : SQLITE_NULL; }
sqlite3_int64 sqlite3_column_int64(sqlite3_stmt *st, int i) { return st ? hdgl_column_int(st->h, i) : 0; }
int sqlite3_column_int(sqlite3_stmt *st, int i) { return (int)sqlite3_column_int64(st, i); }
double sqlite3_column_double(sqlite3_stmt *st, int i) { return st ? hdgl_column_double(st->h, i) : 0; }
const unsigned char *sqlite3_column_text(sqlite3_stmt *st, int i) { return st ? (const unsigned char *)hdgl_column_text(st->h, i, NULL) : NULL; }
const void *sqlite3_column_blob(sqlite3_stmt *st, int i) { return sqlite3_column_text(st, i); }
int sqlite3_column_bytes(sqlite3_stmt *st, int i) { int n = 0; if (st) hdgl_column_text(st->h, i, &n); return n; }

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

#define NO_FN "user functions are not served by HDGL-SQL"
int sqlite3_create_function_v2(sqlite3 *db, const char *name, int n, int enc, void *app,
    void (*f)(sqlite3_context *, int, sqlite3_value **), void (*s)(sqlite3_context *, int, sqlite3_value **),
    void (*fin)(sqlite3_context *), void (*destroy)(void *)) {
    (void)name; (void)n; (void)enc; (void)f; (void)s; (void)fin;
    if (!f && !s && !fin) return ok(db);               /* removing a function there is none of */
    if (destroy) destroy(app);
    return set_err(db, SQLITE_ERROR, NO_FN);
}
int sqlite3_create_window_function(sqlite3 *db, const char *name, int n, int enc, void *app,
    void (*s)(sqlite3_context *, int, sqlite3_value **), void (*fin)(sqlite3_context *), void (*val)(sqlite3_context *),
    void (*inv)(sqlite3_context *, int, sqlite3_value **), void (*destroy)(void *)) {
    (void)name; (void)n; (void)enc; (void)fin; (void)val; (void)inv;
    if (!s) return ok(db);
    if (destroy) destroy(app);
    return set_err(db, SQLITE_ERROR, NO_FN);
}
int sqlite3_create_collation_v2(sqlite3 *db, const char *name, int enc, void *arg,
    int (*cmp)(void *, int, const void *, int, const void *), void (*destroy)(void *)) {
    (void)name; (void)enc;
    if (!cmp) return ok(db);
    if (destroy) destroy(arg);
    return set_err(db, SQLITE_ERROR, "collations are not served by HDGL-SQL");
}
void *sqlite3_aggregate_context(sqlite3_context *c, int n) { (void)c; (void)n; return NULL; }
void *sqlite3_user_data(sqlite3_context *c) { (void)c; return NULL; }
sqlite3 *sqlite3_context_db_handle(sqlite3_context *c) { (void)c; return NULL; }
void sqlite3_result_null(sqlite3_context *c) { (void)c; }
void sqlite3_result_int64(sqlite3_context *c, sqlite3_int64 v) { (void)c; (void)v; }
void sqlite3_result_double(sqlite3_context *c, double v) { (void)c; (void)v; }
void sqlite3_result_text(sqlite3_context *c, const char *s, int n, void (*d)(void *)) { (void)c; (void)n; done_with(s, d); }
void sqlite3_result_blob(sqlite3_context *c, const void *p, int n, void (*d)(void *)) { (void)c; (void)n; done_with(p, d); }
void sqlite3_result_error(sqlite3_context *c, const char *m, int n) { (void)c; (void)m; (void)n; }
void sqlite3_result_error_nomem(sqlite3_context *c) { (void)c; }
void sqlite3_result_error_toobig(sqlite3_context *c) { (void)c; }
int sqlite3_value_type(sqlite3_value *v) { (void)v; return SQLITE_NULL; }
sqlite3_int64 sqlite3_value_int64(sqlite3_value *v) { (void)v; return 0; }
double sqlite3_value_double(sqlite3_value *v) { (void)v; return 0; }
const unsigned char *sqlite3_value_text(sqlite3_value *v) { (void)v; return NULL; }
const void *sqlite3_value_blob(sqlite3_value *v) { (void)v; return NULL; }
int sqlite3_value_bytes(sqlite3_value *v) { (void)v; return 0; }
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
