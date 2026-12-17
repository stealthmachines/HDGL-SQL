/*
 * sqlite3.h (HDGL-SQL compat)  -  the sqlite3 C API, served by HDGL-SQL
 *
 * Written for HDGL-SQL: the names, numbers and calling shapes of the sqlite3
 * C API, so that programs and language bindings built for sqlite3 can link
 * against libhdgl_sqlite3 (installed as libsqlite3.so.0 / sqlite3.dll) and
 * run on the HDGL strand store. A "filename" is an HDGL-SQL directory.
 * What is served and what is refused: see README.md, "sqlite3 C API".
 */
#ifndef HDGL_COMPAT_SQLITE3_H
#define HDGL_COMPAT_SQLITE3_H
#include <stdarg.h>
#ifdef __cplusplus
extern "C" {
#endif

#ifndef SQLITE_API
# if defined(_WIN32)
#  define SQLITE_API __declspec(dllexport)
# else
#  define SQLITE_API __attribute__((visibility("default")))
# endif
#endif

#define SQLITE_VERSION        "3.46.1"
#define SQLITE_VERSION_NUMBER 3046001
#define SQLITE_SOURCE_ID      "HDGL-SQL v0.4 sqlite3 C API"

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
typedef struct sqlite3_value sqlite3_value;
typedef struct sqlite3_context sqlite3_context;
typedef struct sqlite3_backup sqlite3_backup;
typedef struct sqlite3_blob sqlite3_blob;
typedef long long sqlite3_int64;
typedef unsigned long long sqlite3_uint64;
typedef sqlite3_int64 sqlite_int64;
typedef sqlite3_uint64 sqlite_uint64;
typedef void (*sqlite3_destructor_type)(void *);
typedef int (*sqlite3_callback)(void *, int, char **, char **);

#define SQLITE_STATIC    ((sqlite3_destructor_type)0)
#define SQLITE_TRANSIENT ((sqlite3_destructor_type)-1)

/* result codes */
#define SQLITE_OK          0
#define SQLITE_ERROR       1
#define SQLITE_INTERNAL    2
#define SQLITE_PERM        3
#define SQLITE_ABORT       4
#define SQLITE_BUSY        5
#define SQLITE_LOCKED      6
#define SQLITE_NOMEM       7
#define SQLITE_READONLY    8
#define SQLITE_INTERRUPT   9
#define SQLITE_IOERR      10
#define SQLITE_CORRUPT    11
#define SQLITE_NOTFOUND   12
#define SQLITE_FULL       13
#define SQLITE_CANTOPEN   14
#define SQLITE_PROTOCOL   15
#define SQLITE_EMPTY      16
#define SQLITE_SCHEMA     17
#define SQLITE_TOOBIG     18
#define SQLITE_CONSTRAINT 19
#define SQLITE_MISMATCH   20
#define SQLITE_MISUSE     21
#define SQLITE_NOLFS      22
#define SQLITE_AUTH       23
#define SQLITE_FORMAT     24
#define SQLITE_RANGE      25
#define SQLITE_NOTADB     26
#define SQLITE_NOTICE     27
#define SQLITE_WARNING    28
#define SQLITE_ROW        100
#define SQLITE_DONE       101
#define SQLITE_CONSTRAINT_NOTNULL    (SQLITE_CONSTRAINT | (5 << 8))
#define SQLITE_CONSTRAINT_PRIMARYKEY (SQLITE_CONSTRAINT | (6 << 8))
#define SQLITE_CONSTRAINT_UNIQUE     (SQLITE_CONSTRAINT | (8 << 8))
#define SQLITE_CONSTRAINT_FOREIGNKEY (SQLITE_CONSTRAINT | (3 << 8))

/* open flags */
#define SQLITE_OPEN_READONLY      0x00000001
#define SQLITE_OPEN_READWRITE     0x00000002
#define SQLITE_OPEN_CREATE        0x00000004
#define SQLITE_OPEN_URI           0x00000040
#define SQLITE_OPEN_MEMORY        0x00000080
#define SQLITE_OPEN_NOMUTEX       0x00008000
#define SQLITE_OPEN_FULLMUTEX     0x00010000
#define SQLITE_OPEN_SHAREDCACHE   0x00020000
#define SQLITE_OPEN_PRIVATECACHE  0x00040000
#define SQLITE_OPEN_NOFOLLOW      0x01000000
#define SQLITE_OPEN_EXRESCODE     0x02000000

/* types */
#define SQLITE_INTEGER 1
#define SQLITE_FLOAT   2
#define SQLITE_TEXT    3
#define SQLITE_BLOB    4
#define SQLITE_NULL    5
#define SQLITE_UTF8    1

/* trace */
#define SQLITE_TRACE_STMT    0x01
#define SQLITE_TRACE_PROFILE 0x02
#define SQLITE_TRACE_ROW     0x04
#define SQLITE_TRACE_CLOSE   0x08

/* transaction state */
#define SQLITE_TXN_NONE  0
#define SQLITE_TXN_READ  1
#define SQLITE_TXN_WRITE 2

#define SQLITE_PREPARE_PERSISTENT 0x01

/* the library */
SQLITE_API const char *sqlite3_libversion(void);
SQLITE_API int sqlite3_libversion_number(void);
SQLITE_API const char *sqlite3_sourceid(void);
SQLITE_API int sqlite3_threadsafe(void);
SQLITE_API int sqlite3_initialize(void);
SQLITE_API int sqlite3_shutdown(void);
SQLITE_API void *sqlite3_malloc(int n);
SQLITE_API void *sqlite3_malloc64(sqlite3_uint64 n);
SQLITE_API void *sqlite3_realloc(void *p, int n);
SQLITE_API void *sqlite3_realloc64(void *p, sqlite3_uint64 n);
SQLITE_API void sqlite3_free(void *p);
SQLITE_API int sqlite3_complete(const char *sql);
SQLITE_API int sqlite3_sleep(int ms);
SQLITE_API int sqlite3_stricmp(const char *a, const char *b);
SQLITE_API int sqlite3_strnicmp(const char *a, const char *b, int n);
SQLITE_API const char *sqlite3_errstr(int rc);
SQLITE_API char *sqlite3_mprintf(const char *fmt, ...);
SQLITE_API char *sqlite3_vmprintf(const char *fmt, va_list ap);
SQLITE_API char *sqlite3_snprintf(int n, char *buf, const char *fmt, ...);
SQLITE_API char *sqlite3_vsnprintf(int n, char *buf, const char *fmt, va_list ap);
SQLITE_API int sqlite3_enable_shared_cache(int onoff);
SQLITE_API int sqlite3_file_control(sqlite3 *db, const char *name, int op, void *arg);
SQLITE_API extern char *sqlite3_temp_directory;
SQLITE_API extern char *sqlite3_data_directory;

/* connections */
SQLITE_API int sqlite3_open(const char *filename, sqlite3 **db);
SQLITE_API int sqlite3_open_v2(const char *filename, sqlite3 **db, int flags, const char *vfs);
SQLITE_API int sqlite3_close(sqlite3 *db);
SQLITE_API int sqlite3_close_v2(sqlite3 *db);
SQLITE_API int sqlite3_exec(sqlite3 *db, const char *sql, sqlite3_callback cb, void *arg, char **errmsg);
SQLITE_API int sqlite3_errcode(sqlite3 *db);
SQLITE_API int sqlite3_extended_errcode(sqlite3 *db);
SQLITE_API const char *sqlite3_errmsg(sqlite3 *db);
SQLITE_API int sqlite3_extended_result_codes(sqlite3 *db, int onoff);
SQLITE_API int sqlite3_changes(sqlite3 *db);
SQLITE_API sqlite3_int64 sqlite3_changes64(sqlite3 *db);
SQLITE_API int sqlite3_total_changes(sqlite3 *db);
SQLITE_API sqlite3_int64 sqlite3_total_changes64(sqlite3 *db);
SQLITE_API sqlite3_int64 sqlite3_last_insert_rowid(sqlite3 *db);
SQLITE_API int sqlite3_get_autocommit(sqlite3 *db);
SQLITE_API int sqlite3_txn_state(sqlite3 *db, const char *schema);
SQLITE_API int sqlite3_busy_timeout(sqlite3 *db, int ms);
SQLITE_API int sqlite3_busy_handler(sqlite3 *db, int (*cb)(void *, int), void *arg);
SQLITE_API void sqlite3_interrupt(sqlite3 *db);
SQLITE_API int sqlite3_limit(sqlite3 *db, int id, int newval);
SQLITE_API int sqlite3_db_config(sqlite3 *db, int op, ...);
SQLITE_API const char *sqlite3_db_filename(sqlite3 *db, const char *name);
SQLITE_API int sqlite3_db_readonly(sqlite3 *db, const char *name);
SQLITE_API int sqlite3_trace_v2(sqlite3 *db, unsigned mask, int (*cb)(unsigned, void *, void *, void *), void *ctx);
SQLITE_API void sqlite3_progress_handler(sqlite3 *db, int n, int (*cb)(void *), void *arg);
SQLITE_API int sqlite3_set_authorizer(sqlite3 *db, int (*cb)(void *, int, const char *, const char *, const char *, const char *), void *arg);
SQLITE_API int sqlite3_enable_load_extension(sqlite3 *db, int onoff);
SQLITE_API int sqlite3_load_extension(sqlite3 *db, const char *file, const char *proc, char **errmsg);
SQLITE_API sqlite3_stmt *sqlite3_next_stmt(sqlite3 *db, sqlite3_stmt *st);

/* statements */
SQLITE_API int sqlite3_prepare(sqlite3 *db, const char *sql, int nbyte, sqlite3_stmt **st, const char **tail);
SQLITE_API int sqlite3_prepare_v2(sqlite3 *db, const char *sql, int nbyte, sqlite3_stmt **st, const char **tail);
SQLITE_API int sqlite3_prepare_v3(sqlite3 *db, const char *sql, int nbyte, unsigned flags, sqlite3_stmt **st, const char **tail);
SQLITE_API int sqlite3_step(sqlite3_stmt *st);
SQLITE_API int sqlite3_reset(sqlite3_stmt *st);
SQLITE_API int sqlite3_finalize(sqlite3_stmt *st);
SQLITE_API int sqlite3_clear_bindings(sqlite3_stmt *st);
SQLITE_API const char *sqlite3_sql(sqlite3_stmt *st);
SQLITE_API char *sqlite3_expanded_sql(sqlite3_stmt *st);
SQLITE_API sqlite3 *sqlite3_db_handle(sqlite3_stmt *st);
SQLITE_API int sqlite3_stmt_readonly(sqlite3_stmt *st);
SQLITE_API int sqlite3_stmt_busy(sqlite3_stmt *st);
SQLITE_API int sqlite3_data_count(sqlite3_stmt *st);

SQLITE_API int sqlite3_bind_parameter_count(sqlite3_stmt *st);
SQLITE_API const char *sqlite3_bind_parameter_name(sqlite3_stmt *st, int i);
SQLITE_API int sqlite3_bind_parameter_index(sqlite3_stmt *st, const char *name);
SQLITE_API int sqlite3_bind_null(sqlite3_stmt *st, int i);
SQLITE_API int sqlite3_bind_int(sqlite3_stmt *st, int i, int v);
SQLITE_API int sqlite3_bind_int64(sqlite3_stmt *st, int i, sqlite3_int64 v);
SQLITE_API int sqlite3_bind_double(sqlite3_stmt *st, int i, double v);
SQLITE_API int sqlite3_bind_text(sqlite3_stmt *st, int i, const char *s, int n, void (*d)(void *));
SQLITE_API int sqlite3_bind_text64(sqlite3_stmt *st, int i, const char *s, sqlite3_uint64 n, void (*d)(void *), unsigned char enc);
SQLITE_API int sqlite3_bind_blob(sqlite3_stmt *st, int i, const void *p, int n, void (*d)(void *));
SQLITE_API int sqlite3_bind_blob64(sqlite3_stmt *st, int i, const void *p, sqlite3_uint64 n, void (*d)(void *));
SQLITE_API int sqlite3_bind_zeroblob(sqlite3_stmt *st, int i, int n);

SQLITE_API int sqlite3_column_count(sqlite3_stmt *st);
SQLITE_API const char *sqlite3_column_name(sqlite3_stmt *st, int i);
SQLITE_API const char *sqlite3_column_decltype(sqlite3_stmt *st, int i);
SQLITE_API int sqlite3_column_type(sqlite3_stmt *st, int i);
SQLITE_API int sqlite3_column_int(sqlite3_stmt *st, int i);
SQLITE_API sqlite3_int64 sqlite3_column_int64(sqlite3_stmt *st, int i);
SQLITE_API double sqlite3_column_double(sqlite3_stmt *st, int i);
SQLITE_API const unsigned char *sqlite3_column_text(sqlite3_stmt *st, int i);
SQLITE_API const void *sqlite3_column_blob(sqlite3_stmt *st, int i);
SQLITE_API int sqlite3_column_bytes(sqlite3_stmt *st, int i);

/* refused (no user functions, collations, BLOB handles, backups or extensions):
 * each returns an error code or NULL, so callers report it */
SQLITE_API int sqlite3_create_function_v2(sqlite3 *db, const char *name, int n, int enc, void *app,
    void (*f)(sqlite3_context *, int, sqlite3_value **), void (*s)(sqlite3_context *, int, sqlite3_value **),
    void (*fin)(sqlite3_context *), void (*destroy)(void *));
SQLITE_API int sqlite3_create_window_function(sqlite3 *db, const char *name, int n, int enc, void *app,
    void (*s)(sqlite3_context *, int, sqlite3_value **), void (*fin)(sqlite3_context *), void (*val)(sqlite3_context *),
    void (*inv)(sqlite3_context *, int, sqlite3_value **), void (*destroy)(void *));
SQLITE_API int sqlite3_create_collation_v2(sqlite3 *db, const char *name, int enc, void *arg,
    int (*cmp)(void *, int, const void *, int, const void *), void (*destroy)(void *));
SQLITE_API void *sqlite3_aggregate_context(sqlite3_context *c, int n);
SQLITE_API void *sqlite3_user_data(sqlite3_context *c);
SQLITE_API sqlite3 *sqlite3_context_db_handle(sqlite3_context *c);
SQLITE_API void sqlite3_result_null(sqlite3_context *c);
SQLITE_API void sqlite3_result_int64(sqlite3_context *c, sqlite3_int64 v);
SQLITE_API void sqlite3_result_double(sqlite3_context *c, double v);
SQLITE_API void sqlite3_result_text(sqlite3_context *c, const char *s, int n, void (*d)(void *));
SQLITE_API void sqlite3_result_blob(sqlite3_context *c, const void *p, int n, void (*d)(void *));
SQLITE_API void sqlite3_result_error(sqlite3_context *c, const char *msg, int n);
SQLITE_API void sqlite3_result_error_nomem(sqlite3_context *c);
SQLITE_API void sqlite3_result_error_toobig(sqlite3_context *c);
SQLITE_API int sqlite3_value_type(sqlite3_value *v);
SQLITE_API sqlite3_int64 sqlite3_value_int64(sqlite3_value *v);
SQLITE_API double sqlite3_value_double(sqlite3_value *v);
SQLITE_API const unsigned char *sqlite3_value_text(sqlite3_value *v);
SQLITE_API const void *sqlite3_value_blob(sqlite3_value *v);
SQLITE_API int sqlite3_value_bytes(sqlite3_value *v);
SQLITE_API sqlite3_backup *sqlite3_backup_init(sqlite3 *dst, const char *dn, sqlite3 *src, const char *sn);
SQLITE_API int sqlite3_backup_step(sqlite3_backup *b, int n);
SQLITE_API int sqlite3_backup_finish(sqlite3_backup *b);
SQLITE_API int sqlite3_backup_remaining(sqlite3_backup *b);
SQLITE_API int sqlite3_backup_pagecount(sqlite3_backup *b);
SQLITE_API int sqlite3_blob_open(sqlite3 *db, const char *d, const char *t, const char *c, sqlite3_int64 row, int flags, sqlite3_blob **b);
SQLITE_API int sqlite3_blob_close(sqlite3_blob *b);
SQLITE_API int sqlite3_blob_bytes(sqlite3_blob *b);
SQLITE_API int sqlite3_blob_read(sqlite3_blob *b, void *p, int n, int off);
SQLITE_API int sqlite3_blob_write(sqlite3_blob *b, const void *p, int n, int off);
SQLITE_API unsigned char *sqlite3_serialize(sqlite3 *db, const char *schema, sqlite3_int64 *size, unsigned flags);
SQLITE_API int sqlite3_deserialize(sqlite3 *db, const char *schema, unsigned char *data, sqlite3_int64 sz, sqlite3_int64 cap, unsigned flags);

#ifdef __cplusplus
}
#endif
#endif
