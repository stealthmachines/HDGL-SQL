/*
 * hdgl_sql.h  —  HDGL-SQL v0.5: a SQLite-style front end on the strand store
 *
 * What it is
 * ──────────
 * A small SQL dialect, parsed and run in plain C on top of zchg_store.
 * It maps SQL words onto what the store already had in v0.2:
 *
 *   SQL                      store (v0.2 equivalent)
 *   ───────────────────────  ─────────────────────────────────────────────
 *   table                    record_type
 *   row                      one record (latest frame for a key)
 *   PRIMARY KEY lookup       phi-tau address of "table/<pk>" -> O(1) get
 *   columns                  fields of the record's JSON payload
 *   REFERENCES (one per      lattice_ref = phi address of the parent row,
 *   table, the "parent")     so scan_ref / ancestry still work
 *   SELECT * FROM t          scan_type(t)
 *   DELETE                   tombstone frame (history stays on disk)
 *
 * Extra columns every row has:  rowid  _key  _phi  _parent  _strand
 *                               _authority  _ts  _type  (_deleted in HISTORY)
 *
 * Supported statements
 * ────────────────────
 *   CREATE TABLE [IF NOT EXISTS] t (col [type] [PRIMARY KEY] [REFERENCES u], ...)
 *   DROP TABLE [IF EXISTS] t
 *   INSERT [OR REPLACE] INTO t [(cols)] VALUES (...), (...)
 *   SELECT [DISTINCT] cols FROM t [AS a] [HISTORY]
 *          [[LEFT] JOIN u [AS b] ON expr]...
 *          [WHERE expr] [GROUP BY expr,...] [HAVING expr]
 *          [ORDER BY expr [ASC|DESC],...] [LIMIT n [OFFSET m]]
 *   UPDATE t SET col = expr, ... [WHERE expr]
 *   DELETE FROM t [WHERE expr]
 *   BEGIN / COMMIT  (accepted; writes are appended as they happen)
 *
 * Expressions: literals, columns, + - * / % ||, = == != <> < <= > >=,
 *   AND OR NOT, IS [NOT] NULL, [NOT] LIKE, [NOT] IN (...), [NOT] BETWEEN,
 *   functions LOWER UPPER LENGTH ABS COALESCE IFNULL SUBSTR TYPEOF PHI,
 *   aggregates COUNT(*) COUNT SUM AVG MIN MAX TOTAL.
 *
 * Fast paths (planner)
 * ────────────────────
 *   WHERE pk = <const>  or  _phi = <const>        -> one index probe
 *   JOIN u ON u.pk = <expr of earlier tables>     -> one probe per row
 *   JOIN u ON u._phi = t._parent                  -> one probe per row
 *   any other  a = b  join                        -> hash join
 *   everything else                               -> nested loop
 *
 * Prepared statements (hdgl_prepare/bind/run) parse once; a prepared SELECT
 * that pins a key keeps its plan between runs (the key lane). Rows are
 * decoded once into schema column order and cached on the record.
 *
 * Single-threaded, like the store underneath.
 */
#ifndef HDGL_SQL_H
#define HDGL_SQL_H

#include "zchg_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hdgl_db hdgl_db;

/* Same shape as sqlite3_exec's callback. vals[i] is NULL for SQL NULL.
 * Return non-zero to stop the statement early. */
typedef int (*hdgl_callback)(void *user, int ncol, char **vals, char **names);

#define HDGL_OK      0
#define HDGL_ERROR   1
#define HDGL_ABORT   4

/* Open (or create) a store directory. secret may be NULL/"" for unsigned frames. */
int  hdgl_open(const char *dir, const char *secret, hdgl_db **out);
int  hdgl_open_ex(const char *dir, const char *secret, uint32_t strand_count, hdgl_db **out);

/* Use a store you already opened; hdgl_close() will not close it. */
int  hdgl_wrap(zchg_store_t *store, hdgl_db **out);

void hdgl_close(hdgl_db *db);

/* Run one or more ';'-separated statements. On error *errmsg (if given) is
 * set to a heap string; free it with hdgl_free(). */
int  hdgl_exec(hdgl_db *db, const char *sql, hdgl_callback cb, void *user, char **errmsg);

void hdgl_free(void *p);

/* Prepared statements: parsed once, run many times with new bindings.
 * Parameters are ? (numbered left to right) or ?N (1-based). Bound text is
 * copied. hdgl_run() calls cb per row, like hdgl_exec(). */
typedef struct hdgl_stmt hdgl_stmt;
int  hdgl_prepare(hdgl_db *db, const char *sql, hdgl_stmt **out, char **errmsg);
int  hdgl_bind_count(hdgl_stmt *st);
int  hdgl_bind_null(hdgl_stmt *st, int i);
int  hdgl_bind_int(hdgl_stmt *st, int i, long long v);
int  hdgl_bind_double(hdgl_stmt *st, int i, double v);
int  hdgl_bind_text(hdgl_stmt *st, int i, const char *s, int len);   /* len < 0: strlen */
int  hdgl_run(hdgl_stmt *st, hdgl_callback cb, void *user, char **errmsg);
void hdgl_finalize(hdgl_stmt *st);

/* Step API, the sqlite3 shape (for bindings): the first hdgl_step runs the
 * statement and keeps its rows; each step then moves one row. A step after
 * HDGL_DONE runs the statement again. Values stay valid until the next reset.
 * Column types as sqlite3's: 1 integer, 2 float, 3 text, 5 NULL. An integer
 * past 64 bits (SQL integers are exact up to |v| < 2^4095) reports 3 and its
 * exact digits from hdgl_column_text; hdgl_column_int holds it at the end of
 * the 64-bit range, hdgl_column_double gives the nearest double. */
#define HDGL_ROW     100
#define HDGL_DONE    101
#define HDGL_INTEGER 1
#define HDGL_FLOAT   2
#define HDGL_TEXT    3
#define HDGL_NULL    5
int  hdgl_step(hdgl_stmt *st);                 /* HDGL_ROW, HDGL_DONE or HDGL_ERROR (hdgl_errmsg) */
int  hdgl_reset(hdgl_stmt *st);                /* bindings stay */
int  hdgl_column_count(hdgl_stmt *st);         /* also before the first step */
const char *hdgl_column_name(hdgl_stmt *st, int i);
const char *hdgl_column_decltype(hdgl_stmt *st, int i);   /* declared type of the column it comes from, else NULL */
const char *hdgl_column_table(hdgl_stmt *st, int i);      /* table it comes from, else NULL */
const char *hdgl_column_origin(hdgl_stmt *st, int i);     /* column it comes from, else NULL */
int  hdgl_column_type(hdgl_stmt *st, int i);
long long hdgl_column_int(hdgl_stmt *st, int i);
double hdgl_column_double(hdgl_stmt *st, int i);
const char *hdgl_column_text(hdgl_stmt *st, int i, int *len);   /* NULL for NULL */
const char *hdgl_errmsg(hdgl_db *db);          /* the last hdgl_step error */
int  hdgl_extended_errcode(hdgl_db *db);       /* its sqlite3 extended code when it was a key clash, else 0 */
long long hdgl_last_rowid(hdgl_db *db);        /* integer key of the last row inserted */
long long hdgl_total_changes(hdgl_db *db);
int  hdgl_in_batch(hdgl_db *db);               /* inside BEGIN ... COMMIT */
int  hdgl_stmt_readonly(hdgl_stmt *st);
const char *hdgl_stmt_sql(hdgl_stmt *st);
hdgl_db *hdgl_stmt_db(hdgl_stmt *st);

/* Scalar functions of your own, called from SQL by name (C build). argv
 * holds the arguments (text as given, NUL-terminated; integers past 64 bits
 * come as their exact digits, type HDGL_TEXT). Set *out; out->s must stay
 * valid until the function returns (it is copied). Return HDGL_OK, or
 * HDGL_ERROR with *err a malloc'd message. nargs -1 takes any count; a name
 * may be registered once per argument count. fn NULL removes it. Your
 * functions are looked up before the built-in ones. */
typedef struct { int type; long long i; double r; const char *s; int n; } hdgl_value;
typedef int (*hdgl_func)(void *user, int argc, const hdgl_value *argv, hdgl_value *out, char **err);
int  hdgl_create_function(hdgl_db *db, const char *name, int nargs, void *user, hdgl_func fn);

/* Table descriptions (for PRAGMA table_info and the sqlite3 metadata calls).
 * hdgl_table_name: the i-th declared table, NULL past the end.
 * hdgl_table_column: column i of table; 1 = filled, 0 = past the last column,
 * -1 = no such table. dflt gets the default as SQL text ("" when none,
 * *has_dflt 0); ref gets the REFERENCES table or NULL. */
const char *hdgl_table_name(hdgl_db *db, int i);
int  hdgl_table_column(hdgl_db *db, const char *table, int i, const char **name, const char **type,
                       int *notnull, int *pk, char *dflt, size_t dlen, int *has_dflt, const char **ref);
void hdgl_set_last_rowid(hdgl_db *db, long long v);
/* on: a FROM name that is no declared table and has no stored rows fails with
 * "no such table" (as sqlite3 does). Off (default): it reads as an empty record type. */
void hdgl_set_strict_tables(hdgl_db *db, int on);

/* Rows written by the last INSERT/UPDATE/DELETE. */
int  hdgl_changes(hdgl_db *db);

/* The store underneath, for the raw API (put/get/scan/signals). */
zchg_store_t *hdgl_store(hdgl_db *db);

#ifdef __cplusplus
}
#endif

#endif /* HDGL_SQL_H */
