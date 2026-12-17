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
#define SQLITE_SOURCE_ID      "HDGL-SQL v0.6 sqlite3 C API"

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
#ifdef SQLITE_ENABLE_NORMALIZE
SQLITE_API const char *sqlite3_normalized_sql(sqlite3_stmt *st);
#endif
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


/* more of the API's numbers */
typedef struct sqlite3_mutex sqlite3_mutex;
typedef struct sqlite3_str sqlite3_str;
typedef struct sqlite3_vfs sqlite3_vfs;
typedef struct sqlite3_module sqlite3_module;
typedef struct sqlite3_index_info sqlite3_index_info;
typedef const char *sqlite3_filename;
#define SQLITE_UTF16LE        2
#define SQLITE_UTF16BE        3
#define SQLITE_UTF16          4
#define SQLITE_ANY            5
#define SQLITE_UTF16_ALIGNED  8
#define SQLITE_DETERMINISTIC  0x000000800
#define SQLITE_DIRECTONLY     0x000080000
#define SQLITE_SUBTYPE        0x000100000
#define SQLITE_INNOCUOUS      0x000200000
#define SQLITE_RESULT_SUBTYPE 0x001000000
#define SQLITE_DENY   1
#define SQLITE_IGNORE 2
#define SQLITE_DELETE 9
#define SQLITE_INSERT 18
#define SQLITE_UPDATE 23
#define SQLITE_CONSTRAINT_COMMITHOOK (SQLITE_CONSTRAINT | (2 << 8))
#define SQLITE_MUTEX_FAST           0
#define SQLITE_MUTEX_RECURSIVE      1
#define SQLITE_MUTEX_STATIC_MAIN    2
#define SQLITE_MUTEX_STATIC_MEM     3
#define SQLITE_CHECKPOINT_PASSIVE   0
#define SQLITE_CHECKPOINT_FULL      1
#define SQLITE_CHECKPOINT_RESTART   2
#define SQLITE_CHECKPOINT_TRUNCATE  3
#define SQLITE_DBCONFIG_MAINDBNAME            1000
#define SQLITE_DBCONFIG_LOOKASIDE             1001
#define SQLITE_DBCONFIG_ENABLE_FKEY           1002
#define SQLITE_DBCONFIG_ENABLE_TRIGGER        1003
#define SQLITE_DBCONFIG_ENABLE_FTS3_TOKENIZER 1004
#define SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION 1005
#define SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE      1006
#define SQLITE_DBCONFIG_ENABLE_QPSG           1007
#define SQLITE_DBCONFIG_TRIGGER_EQP           1008
#define SQLITE_DBCONFIG_RESET_DATABASE        1009
#define SQLITE_DBCONFIG_DEFENSIVE             1010
#define SQLITE_DBCONFIG_WRITABLE_SCHEMA       1011
#define SQLITE_DBCONFIG_LEGACY_ALTER_TABLE    1012
#define SQLITE_DBCONFIG_DQS_DML               1013
#define SQLITE_DBCONFIG_DQS_DDL               1014
#define SQLITE_DBCONFIG_ENABLE_VIEW           1015
#define SQLITE_DBCONFIG_LEGACY_FILE_FORMAT    1016
#define SQLITE_DBCONFIG_TRUSTED_SCHEMA        1017
#define SQLITE_DBCONFIG_STMT_SCANSTATUS       1018
#define SQLITE_DBCONFIG_REVERSE_SCANORDER     1019
#define SQLITE_CONFIG_SINGLETHREAD  1
#define SQLITE_CONFIG_MULTITHREAD   2
#define SQLITE_CONFIG_SERIALIZED    3
#define SQLITE_CONFIG_URI          17
#define SQLITE_CONFIG_LOG          16
#define SQLITE_LIMIT_LENGTH        0
#define SQLITE_LIMIT_SQL_LENGTH    1
#define SQLITE_LIMIT_COLUMN        2
#define SQLITE_LIMIT_VARIABLE_NUMBER 9
SQLITE_API extern const char sqlite3_version[];


/* The rest of the sqlite3 interface: its numbers and the shapes of the
 * structs a binding fills in (virtual tables, VFS, memory and mutex hooks),
 * so a binding written for sqlite3 compiles unchanged. HDGL-SQL answers the
 * calls that use them with an error code (see src/hdgl_sqlite3.c). */
typedef struct sqlite3_file sqlite3_file;
typedef struct sqlite3_io_methods sqlite3_io_methods;
typedef struct sqlite3_mem_methods sqlite3_mem_methods;
typedef struct sqlite3_vtab sqlite3_vtab;
typedef struct sqlite3_vtab_cursor sqlite3_vtab_cursor;
typedef struct sqlite3_mutex_methods sqlite3_mutex_methods;
typedef struct sqlite3_pcache sqlite3_pcache;
typedef struct sqlite3_pcache_page sqlite3_pcache_page;
typedef struct sqlite3_pcache_methods2 sqlite3_pcache_methods2;
typedef struct sqlite3_pcache_methods sqlite3_pcache_methods;
typedef struct sqlite3_rtree_geometry sqlite3_rtree_geometry;
typedef struct sqlite3_rtree_query_info sqlite3_rtree_query_info;
typedef struct sqlite3_api_routines sqlite3_api_routines;
typedef double sqlite3_rtree_dbl;
typedef void (*sqlite3_syscall_ptr)(void);
#define SQLITE_ERROR_MISSING_COLLSEQ (SQLITE_ERROR | (1<<8))
#define SQLITE_ERROR_RETRY (SQLITE_ERROR | (2<<8))
#define SQLITE_ERROR_SNAPSHOT (SQLITE_ERROR | (3<<8))
#define SQLITE_IOERR_READ (SQLITE_IOERR | (1<<8))
#define SQLITE_IOERR_SHORT_READ (SQLITE_IOERR | (2<<8))
#define SQLITE_IOERR_WRITE (SQLITE_IOERR | (3<<8))
#define SQLITE_IOERR_FSYNC (SQLITE_IOERR | (4<<8))
#define SQLITE_IOERR_DIR_FSYNC (SQLITE_IOERR | (5<<8))
#define SQLITE_IOERR_TRUNCATE (SQLITE_IOERR | (6<<8))
#define SQLITE_IOERR_FSTAT (SQLITE_IOERR | (7<<8))
#define SQLITE_IOERR_UNLOCK (SQLITE_IOERR | (8<<8))
#define SQLITE_IOERR_RDLOCK (SQLITE_IOERR | (9<<8))
#define SQLITE_IOERR_DELETE (SQLITE_IOERR | (10<<8))
#define SQLITE_IOERR_BLOCKED (SQLITE_IOERR | (11<<8))
#define SQLITE_IOERR_NOMEM (SQLITE_IOERR | (12<<8))
#define SQLITE_IOERR_ACCESS (SQLITE_IOERR | (13<<8))
#define SQLITE_IOERR_CHECKRESERVEDLOCK (SQLITE_IOERR | (14<<8))
#define SQLITE_IOERR_LOCK (SQLITE_IOERR | (15<<8))
#define SQLITE_IOERR_CLOSE (SQLITE_IOERR | (16<<8))
#define SQLITE_IOERR_DIR_CLOSE (SQLITE_IOERR | (17<<8))
#define SQLITE_IOERR_SHMOPEN (SQLITE_IOERR | (18<<8))
#define SQLITE_IOERR_SHMSIZE (SQLITE_IOERR | (19<<8))
#define SQLITE_IOERR_SHMLOCK (SQLITE_IOERR | (20<<8))
#define SQLITE_IOERR_SHMMAP (SQLITE_IOERR | (21<<8))
#define SQLITE_IOERR_SEEK (SQLITE_IOERR | (22<<8))
#define SQLITE_IOERR_DELETE_NOENT (SQLITE_IOERR | (23<<8))
#define SQLITE_IOERR_MMAP (SQLITE_IOERR | (24<<8))
#define SQLITE_IOERR_GETTEMPPATH (SQLITE_IOERR | (25<<8))
#define SQLITE_IOERR_CONVPATH (SQLITE_IOERR | (26<<8))
#define SQLITE_IOERR_VNODE (SQLITE_IOERR | (27<<8))
#define SQLITE_IOERR_AUTH (SQLITE_IOERR | (28<<8))
#define SQLITE_IOERR_BEGIN_ATOMIC (SQLITE_IOERR | (29<<8))
#define SQLITE_IOERR_COMMIT_ATOMIC (SQLITE_IOERR | (30<<8))
#define SQLITE_IOERR_ROLLBACK_ATOMIC (SQLITE_IOERR | (31<<8))
#define SQLITE_IOERR_DATA (SQLITE_IOERR | (32<<8))
#define SQLITE_IOERR_CORRUPTFS (SQLITE_IOERR | (33<<8))
#define SQLITE_IOERR_IN_PAGE (SQLITE_IOERR | (34<<8))
#define SQLITE_LOCKED_SHAREDCACHE (SQLITE_LOCKED |  (1<<8))
#define SQLITE_LOCKED_VTAB (SQLITE_LOCKED |  (2<<8))
#define SQLITE_BUSY_RECOVERY (SQLITE_BUSY   |  (1<<8))
#define SQLITE_BUSY_SNAPSHOT (SQLITE_BUSY   |  (2<<8))
#define SQLITE_BUSY_TIMEOUT (SQLITE_BUSY   |  (3<<8))
#define SQLITE_CANTOPEN_NOTEMPDIR (SQLITE_CANTOPEN | (1<<8))
#define SQLITE_CANTOPEN_ISDIR (SQLITE_CANTOPEN | (2<<8))
#define SQLITE_CANTOPEN_FULLPATH (SQLITE_CANTOPEN | (3<<8))
#define SQLITE_CANTOPEN_CONVPATH (SQLITE_CANTOPEN | (4<<8))
#define SQLITE_CANTOPEN_DIRTYWAL (SQLITE_CANTOPEN | (5<<8))
#define SQLITE_CANTOPEN_SYMLINK (SQLITE_CANTOPEN | (6<<8))
#define SQLITE_CORRUPT_VTAB (SQLITE_CORRUPT | (1<<8))
#define SQLITE_CORRUPT_SEQUENCE (SQLITE_CORRUPT | (2<<8))
#define SQLITE_CORRUPT_INDEX (SQLITE_CORRUPT | (3<<8))
#define SQLITE_READONLY_RECOVERY (SQLITE_READONLY | (1<<8))
#define SQLITE_READONLY_CANTLOCK (SQLITE_READONLY | (2<<8))
#define SQLITE_READONLY_ROLLBACK (SQLITE_READONLY | (3<<8))
#define SQLITE_READONLY_DBMOVED (SQLITE_READONLY | (4<<8))
#define SQLITE_READONLY_CANTINIT (SQLITE_READONLY | (5<<8))
#define SQLITE_READONLY_DIRECTORY (SQLITE_READONLY | (6<<8))
#define SQLITE_ABORT_ROLLBACK (SQLITE_ABORT | (2<<8))
#define SQLITE_CONSTRAINT_CHECK (SQLITE_CONSTRAINT | (1<<8))
#define SQLITE_CONSTRAINT_FUNCTION (SQLITE_CONSTRAINT | (4<<8))
#define SQLITE_CONSTRAINT_TRIGGER (SQLITE_CONSTRAINT | (7<<8))
#define SQLITE_CONSTRAINT_VTAB (SQLITE_CONSTRAINT | (9<<8))
#define SQLITE_CONSTRAINT_ROWID (SQLITE_CONSTRAINT |(10<<8))
#define SQLITE_CONSTRAINT_PINNED (SQLITE_CONSTRAINT |(11<<8))
#define SQLITE_CONSTRAINT_DATATYPE (SQLITE_CONSTRAINT |(12<<8))
#define SQLITE_NOTICE_RECOVER_WAL (SQLITE_NOTICE | (1<<8))
#define SQLITE_NOTICE_RECOVER_ROLLBACK (SQLITE_NOTICE | (2<<8))
#define SQLITE_NOTICE_RBU (SQLITE_NOTICE | (3<<8))
#define SQLITE_WARNING_AUTOINDEX (SQLITE_WARNING | (1<<8))
#define SQLITE_AUTH_USER (SQLITE_AUTH | (1<<8))
#define SQLITE_OK_LOAD_PERMANENTLY (SQLITE_OK | (1<<8))
#define SQLITE_OK_SYMLINK (SQLITE_OK | (2<<8))
#define SQLITE_OPEN_DELETEONCLOSE 0x00000008
#define SQLITE_OPEN_EXCLUSIVE 0x00000010
#define SQLITE_OPEN_AUTOPROXY 0x00000020
#define SQLITE_OPEN_MAIN_DB 0x00000100
#define SQLITE_OPEN_TEMP_DB 0x00000200
#define SQLITE_OPEN_TRANSIENT_DB 0x00000400
#define SQLITE_OPEN_MAIN_JOURNAL 0x00000800
#define SQLITE_OPEN_TEMP_JOURNAL 0x00001000
#define SQLITE_OPEN_SUBJOURNAL 0x00002000
#define SQLITE_OPEN_SUPER_JOURNAL 0x00004000
#define SQLITE_OPEN_WAL 0x00080000
#define SQLITE_OPEN_MASTER_JOURNAL 0x00004000
#define SQLITE_IOCAP_ATOMIC 0x00000001
#define SQLITE_IOCAP_ATOMIC512 0x00000002
#define SQLITE_IOCAP_ATOMIC1K 0x00000004
#define SQLITE_IOCAP_ATOMIC2K 0x00000008
#define SQLITE_IOCAP_ATOMIC4K 0x00000010
#define SQLITE_IOCAP_ATOMIC8K 0x00000020
#define SQLITE_IOCAP_ATOMIC16K 0x00000040
#define SQLITE_IOCAP_ATOMIC32K 0x00000080
#define SQLITE_IOCAP_ATOMIC64K 0x00000100
#define SQLITE_IOCAP_SAFE_APPEND 0x00000200
#define SQLITE_IOCAP_SEQUENTIAL 0x00000400
#define SQLITE_IOCAP_UNDELETABLE_WHEN_OPEN 0x00000800
#define SQLITE_IOCAP_POWERSAFE_OVERWRITE 0x00001000
#define SQLITE_IOCAP_IMMUTABLE 0x00002000
#define SQLITE_IOCAP_BATCH_ATOMIC 0x00004000
#define SQLITE_LOCK_NONE 0
#define SQLITE_LOCK_SHARED 1
#define SQLITE_LOCK_RESERVED 2
#define SQLITE_LOCK_PENDING 3
#define SQLITE_LOCK_EXCLUSIVE 4
#define SQLITE_SYNC_NORMAL 0x00002
#define SQLITE_SYNC_FULL 0x00003
#define SQLITE_SYNC_DATAONLY 0x00010
#define SQLITE_FCNTL_LOCKSTATE 1
#define SQLITE_FCNTL_GET_LOCKPROXYFILE 2
#define SQLITE_FCNTL_SET_LOCKPROXYFILE 3
#define SQLITE_FCNTL_LAST_ERRNO 4
#define SQLITE_FCNTL_SIZE_HINT 5
#define SQLITE_FCNTL_CHUNK_SIZE 6
#define SQLITE_FCNTL_FILE_POINTER 7
#define SQLITE_FCNTL_SYNC_OMITTED 8
#define SQLITE_FCNTL_WIN32_AV_RETRY 9
#define SQLITE_FCNTL_PERSIST_WAL 10
#define SQLITE_FCNTL_OVERWRITE 11
#define SQLITE_FCNTL_VFSNAME 12
#define SQLITE_FCNTL_POWERSAFE_OVERWRITE 13
#define SQLITE_FCNTL_PRAGMA 14
#define SQLITE_FCNTL_BUSYHANDLER 15
#define SQLITE_FCNTL_TEMPFILENAME 16
#define SQLITE_FCNTL_MMAP_SIZE 18
#define SQLITE_FCNTL_TRACE 19
#define SQLITE_FCNTL_HAS_MOVED 20
#define SQLITE_FCNTL_SYNC 21
#define SQLITE_FCNTL_COMMIT_PHASETWO 22
#define SQLITE_FCNTL_WIN32_SET_HANDLE 23
#define SQLITE_FCNTL_WAL_BLOCK 24
#define SQLITE_FCNTL_ZIPVFS 25
#define SQLITE_FCNTL_RBU 26
#define SQLITE_FCNTL_VFS_POINTER 27
#define SQLITE_FCNTL_JOURNAL_POINTER 28
#define SQLITE_FCNTL_WIN32_GET_HANDLE 29
#define SQLITE_FCNTL_PDB 30
#define SQLITE_FCNTL_BEGIN_ATOMIC_WRITE 31
#define SQLITE_FCNTL_COMMIT_ATOMIC_WRITE 32
#define SQLITE_FCNTL_ROLLBACK_ATOMIC_WRITE 33
#define SQLITE_FCNTL_LOCK_TIMEOUT 34
#define SQLITE_FCNTL_DATA_VERSION 35
#define SQLITE_FCNTL_SIZE_LIMIT 36
#define SQLITE_FCNTL_CKPT_DONE 37
#define SQLITE_FCNTL_RESERVE_BYTES 38
#define SQLITE_FCNTL_CKPT_START 39
#define SQLITE_FCNTL_EXTERNAL_READER 40
#define SQLITE_FCNTL_CKSM_FILE 41
#define SQLITE_FCNTL_RESET_CACHE 42
#define SQLITE_GET_LOCKPROXYFILE SQLITE_FCNTL_GET_LOCKPROXYFILE
#define SQLITE_SET_LOCKPROXYFILE SQLITE_FCNTL_SET_LOCKPROXYFILE
#define SQLITE_LAST_ERRNO SQLITE_FCNTL_LAST_ERRNO
#define SQLITE_ACCESS_EXISTS 0
#define SQLITE_ACCESS_READWRITE 1
#define SQLITE_ACCESS_READ 2
#define SQLITE_SHM_UNLOCK 1
#define SQLITE_SHM_LOCK 2
#define SQLITE_SHM_SHARED 4
#define SQLITE_SHM_EXCLUSIVE 8
#define SQLITE_SHM_NLOCK 8
#define SQLITE_CONFIG_MALLOC 4
#define SQLITE_CONFIG_GETMALLOC 5
#define SQLITE_CONFIG_SCRATCH 6
#define SQLITE_CONFIG_PAGECACHE 7
#define SQLITE_CONFIG_HEAP 8
#define SQLITE_CONFIG_MEMSTATUS 9
#define SQLITE_CONFIG_MUTEX 10
#define SQLITE_CONFIG_GETMUTEX 11
#define SQLITE_CONFIG_LOOKASIDE 13
#define SQLITE_CONFIG_PCACHE 14
#define SQLITE_CONFIG_GETPCACHE 15
#define SQLITE_CONFIG_PCACHE2 18
#define SQLITE_CONFIG_GETPCACHE2 19
#define SQLITE_CONFIG_COVERING_INDEX_SCAN 20
#define SQLITE_CONFIG_SQLLOG 21
#define SQLITE_CONFIG_MMAP_SIZE 22
#define SQLITE_CONFIG_WIN32_HEAPSIZE 23
#define SQLITE_CONFIG_PCACHE_HDRSZ 24
#define SQLITE_CONFIG_PMASZ 25
#define SQLITE_CONFIG_STMTJRNL_SPILL 26
#define SQLITE_CONFIG_SMALL_MALLOC 27
#define SQLITE_CONFIG_SORTERREF_SIZE 28
#define SQLITE_CONFIG_MEMDB_MAXSIZE 29
#define SQLITE_DBCONFIG_MAX 1019
#define SQLITE_CREATE_INDEX 1
#define SQLITE_CREATE_TABLE 2
#define SQLITE_CREATE_TEMP_INDEX 3
#define SQLITE_CREATE_TEMP_TABLE 4
#define SQLITE_CREATE_TEMP_TRIGGER 5
#define SQLITE_CREATE_TEMP_VIEW 6
#define SQLITE_CREATE_TRIGGER 7
#define SQLITE_CREATE_VIEW 8
#define SQLITE_DROP_INDEX 10
#define SQLITE_DROP_TABLE 11
#define SQLITE_DROP_TEMP_INDEX 12
#define SQLITE_DROP_TEMP_TABLE 13
#define SQLITE_DROP_TEMP_TRIGGER 14
#define SQLITE_DROP_TEMP_VIEW 15
#define SQLITE_DROP_TRIGGER 16
#define SQLITE_DROP_VIEW 17
#define SQLITE_PRAGMA 19
#define SQLITE_READ 20
#define SQLITE_SELECT 21
#define SQLITE_TRANSACTION 22
#define SQLITE_ATTACH 24
#define SQLITE_DETACH 25
#define SQLITE_ALTER_TABLE 26
#define SQLITE_REINDEX 27
#define SQLITE_ANALYZE 28
#define SQLITE_CREATE_VTABLE 29
#define SQLITE_DROP_VTABLE 30
#define SQLITE_FUNCTION 31
#define SQLITE_SAVEPOINT 32
#define SQLITE_COPY 0
#define SQLITE_RECURSIVE 33
#define SQLITE_LIMIT_EXPR_DEPTH 3
#define SQLITE_LIMIT_COMPOUND_SELECT 4
#define SQLITE_LIMIT_VDBE_OP 5
#define SQLITE_LIMIT_FUNCTION_ARG 6
#define SQLITE_LIMIT_ATTACHED 7
#define SQLITE_LIMIT_LIKE_PATTERN_LENGTH 8
#define SQLITE_LIMIT_TRIGGER_DEPTH 10
#define SQLITE_LIMIT_WORKER_THREADS 11
#define SQLITE_PREPARE_NORMALIZE 0x02
#define SQLITE_PREPARE_NO_VTAB 0x04
#define SQLITE_WIN32_DATA_DIRECTORY_TYPE 1
#define SQLITE_WIN32_TEMP_DIRECTORY_TYPE 2
#define SQLITE_INDEX_SCAN_UNIQUE 1
#define SQLITE_INDEX_CONSTRAINT_EQ 2
#define SQLITE_INDEX_CONSTRAINT_GT 4
#define SQLITE_INDEX_CONSTRAINT_LE 8
#define SQLITE_INDEX_CONSTRAINT_LT 16
#define SQLITE_INDEX_CONSTRAINT_GE 32
#define SQLITE_INDEX_CONSTRAINT_MATCH 64
#define SQLITE_INDEX_CONSTRAINT_LIKE 65
#define SQLITE_INDEX_CONSTRAINT_GLOB 66
#define SQLITE_INDEX_CONSTRAINT_REGEXP 67
#define SQLITE_INDEX_CONSTRAINT_NE 68
#define SQLITE_INDEX_CONSTRAINT_ISNOT 69
#define SQLITE_INDEX_CONSTRAINT_ISNOTNULL 70
#define SQLITE_INDEX_CONSTRAINT_ISNULL 71
#define SQLITE_INDEX_CONSTRAINT_IS 72
#define SQLITE_INDEX_CONSTRAINT_LIMIT 73
#define SQLITE_INDEX_CONSTRAINT_OFFSET 74
#define SQLITE_INDEX_CONSTRAINT_FUNCTION 150
#define SQLITE_MUTEX_STATIC_MEM2 4
#define SQLITE_MUTEX_STATIC_OPEN 4
#define SQLITE_MUTEX_STATIC_PRNG 5
#define SQLITE_MUTEX_STATIC_LRU 6
#define SQLITE_MUTEX_STATIC_LRU2 7
#define SQLITE_MUTEX_STATIC_PMEM 7
#define SQLITE_MUTEX_STATIC_APP1 8
#define SQLITE_MUTEX_STATIC_APP2 9
#define SQLITE_MUTEX_STATIC_APP3 10
#define SQLITE_MUTEX_STATIC_VFS1 11
#define SQLITE_MUTEX_STATIC_VFS2 12
#define SQLITE_MUTEX_STATIC_VFS3 13
#define SQLITE_MUTEX_STATIC_MASTER 2
#define SQLITE_TESTCTRL_FIRST 5
#define SQLITE_TESTCTRL_PRNG_SAVE 5
#define SQLITE_TESTCTRL_PRNG_RESTORE 6
#define SQLITE_TESTCTRL_PRNG_RESET 7
#define SQLITE_TESTCTRL_FK_NO_ACTION 7
#define SQLITE_TESTCTRL_BITVEC_TEST 8
#define SQLITE_TESTCTRL_FAULT_INSTALL 9
#define SQLITE_TESTCTRL_BENIGN_MALLOC_HOOKS 10
#define SQLITE_TESTCTRL_PENDING_BYTE 11
#define SQLITE_TESTCTRL_ASSERT 12
#define SQLITE_TESTCTRL_ALWAYS 13
#define SQLITE_TESTCTRL_RESERVE 14
#define SQLITE_TESTCTRL_JSON_SELFCHECK 14
#define SQLITE_TESTCTRL_OPTIMIZATIONS 15
#define SQLITE_TESTCTRL_ISKEYWORD 16
#define SQLITE_TESTCTRL_SCRATCHMALLOC 17
#define SQLITE_TESTCTRL_INTERNAL_FUNCTIONS 17
#define SQLITE_TESTCTRL_LOCALTIME_FAULT 18
#define SQLITE_TESTCTRL_EXPLAIN_STMT 19
#define SQLITE_TESTCTRL_ONCE_RESET_THRESHOLD 19
#define SQLITE_TESTCTRL_NEVER_CORRUPT 20
#define SQLITE_TESTCTRL_VDBE_COVERAGE 21
#define SQLITE_TESTCTRL_BYTEORDER 22
#define SQLITE_TESTCTRL_ISINIT 23
#define SQLITE_TESTCTRL_SORTER_MMAP 24
#define SQLITE_TESTCTRL_IMPOSTER 25
#define SQLITE_TESTCTRL_PARSER_COVERAGE 26
#define SQLITE_TESTCTRL_RESULT_INTREAL 27
#define SQLITE_TESTCTRL_PRNG_SEED 28
#define SQLITE_TESTCTRL_EXTRA_SCHEMA_CHECKS 29
#define SQLITE_TESTCTRL_SEEK_COUNT 30
#define SQLITE_TESTCTRL_TRACEFLAGS 31
#define SQLITE_TESTCTRL_TUNE 32
#define SQLITE_TESTCTRL_LOGEST 33
#define SQLITE_TESTCTRL_USELONGDOUBLE 34
#define SQLITE_TESTCTRL_LAST 34
#define SQLITE_STATUS_MEMORY_USED 0
#define SQLITE_STATUS_PAGECACHE_USED 1
#define SQLITE_STATUS_PAGECACHE_OVERFLOW 2
#define SQLITE_STATUS_SCRATCH_USED 3
#define SQLITE_STATUS_SCRATCH_OVERFLOW 4
#define SQLITE_STATUS_MALLOC_SIZE 5
#define SQLITE_STATUS_PARSER_STACK 6
#define SQLITE_STATUS_PAGECACHE_SIZE 7
#define SQLITE_STATUS_SCRATCH_SIZE 8
#define SQLITE_STATUS_MALLOC_COUNT 9
#define SQLITE_DBSTATUS_LOOKASIDE_USED 0
#define SQLITE_DBSTATUS_CACHE_USED 1
#define SQLITE_DBSTATUS_SCHEMA_USED 2
#define SQLITE_DBSTATUS_STMT_USED 3
#define SQLITE_DBSTATUS_LOOKASIDE_HIT 4
#define SQLITE_DBSTATUS_LOOKASIDE_MISS_SIZE 5
#define SQLITE_DBSTATUS_LOOKASIDE_MISS_FULL 6
#define SQLITE_DBSTATUS_CACHE_HIT 7
#define SQLITE_DBSTATUS_CACHE_MISS 8
#define SQLITE_DBSTATUS_CACHE_WRITE 9
#define SQLITE_DBSTATUS_DEFERRED_FKS 10
#define SQLITE_DBSTATUS_CACHE_USED_SHARED 11
#define SQLITE_DBSTATUS_CACHE_SPILL 12
#define SQLITE_DBSTATUS_MAX 12
#define SQLITE_STMTSTATUS_FULLSCAN_STEP 1
#define SQLITE_STMTSTATUS_SORT 2
#define SQLITE_STMTSTATUS_AUTOINDEX 3
#define SQLITE_STMTSTATUS_VM_STEP 4
#define SQLITE_STMTSTATUS_REPREPARE 5
#define SQLITE_STMTSTATUS_RUN 6
#define SQLITE_STMTSTATUS_FILTER_MISS 7
#define SQLITE_STMTSTATUS_FILTER_HIT 8
#define SQLITE_STMTSTATUS_MEMUSED 99
#define SQLITE_VTAB_CONSTRAINT_SUPPORT 1
#define SQLITE_VTAB_INNOCUOUS 2
#define SQLITE_VTAB_DIRECTONLY 3
#define SQLITE_VTAB_USES_ALL_SCHEMAS 4
#define SQLITE_ROLLBACK 1
#define SQLITE_FAIL 3
#define SQLITE_REPLACE 5
#define SQLITE_SCANSTAT_NLOOP 0
#define SQLITE_SCANSTAT_NVISIT 1
#define SQLITE_SCANSTAT_EST 2
#define SQLITE_SCANSTAT_NAME 3
#define SQLITE_SCANSTAT_EXPLAIN 4
#define SQLITE_SCANSTAT_SELECTID 5
#define SQLITE_SCANSTAT_PARENTID 6
#define SQLITE_SCANSTAT_NCYCLE 7
#define SQLITE_SCANSTAT_COMPLEX 0x0001
#define SQLITE_SERIALIZE_NOCOPY 0x001
#define SQLITE_DESERIALIZE_FREEONCLOSE 1
#define SQLITE_DESERIALIZE_RESIZEABLE 2
#define SQLITE_DESERIALIZE_READONLY 4
#define SQLITE_WASI 1
#define SQLITE_THREADSAFE 0
#define SQLITE_SESSION_OBJCONFIG_SIZE 1
#define SQLITE_SESSION_OBJCONFIG_ROWID 2
#define SQLITE_CHANGESETSTART_INVERT 0x0002
#define SQLITE_CHANGESETAPPLY_NOSAVEPOINT 0x0001
#define SQLITE_CHANGESETAPPLY_INVERT 0x0002
#define SQLITE_CHANGESETAPPLY_IGNORENOOP 0x0004
#define SQLITE_CHANGESETAPPLY_FKNOACTION 0x0008
#define SQLITE_CHANGESET_DATA 1
#define SQLITE_CHANGESET_NOTFOUND 2
#define SQLITE_CHANGESET_CONFLICT 3
#define SQLITE_CHANGESET_CONSTRAINT 4
#define SQLITE_CHANGESET_FOREIGN_KEY 5
#define SQLITE_CHANGESET_OMIT 0
#define SQLITE_CHANGESET_REPLACE 1
#define SQLITE_CHANGESET_ABORT 2
#define SQLITE_SESSION_CONFIG_STRMSIZE 1

struct sqlite3_file {
  const struct sqlite3_io_methods *pMethods;  
};
struct sqlite3_io_methods {
  int iVersion;
  int (*xClose)(sqlite3_file*);
  int (*xRead)(sqlite3_file*, void*, int iAmt, sqlite3_int64 iOfst);
  int (*xWrite)(sqlite3_file*, const void*, int iAmt, sqlite3_int64 iOfst);
  int (*xTruncate)(sqlite3_file*, sqlite3_int64 size);
  int (*xSync)(sqlite3_file*, int flags);
  int (*xFileSize)(sqlite3_file*, sqlite3_int64 *pSize);
  int (*xLock)(sqlite3_file*, int);
  int (*xUnlock)(sqlite3_file*, int);
  int (*xCheckReservedLock)(sqlite3_file*, int *pResOut);
  int (*xFileControl)(sqlite3_file*, int op, void *pArg);
  int (*xSectorSize)(sqlite3_file*);
  int (*xDeviceCharacteristics)(sqlite3_file*);
  int (*xShmMap)(sqlite3_file*, int iPg, int pgsz, int, void volatile**);
  int (*xShmLock)(sqlite3_file*, int offset, int n, int flags);
  void (*xShmBarrier)(sqlite3_file*);
  int (*xShmUnmap)(sqlite3_file*, int deleteFlag);
  int (*xFetch)(sqlite3_file*, sqlite3_int64 iOfst, int iAmt, void **pp);
  int (*xUnfetch)(sqlite3_file*, sqlite3_int64 iOfst, void *p);
};
struct sqlite3_vfs {
  int iVersion;            
  int szOsFile;            
  int mxPathname;          
  sqlite3_vfs *pNext;      
  const char *zName;       
  void *pAppData;          
  int (*xOpen)(sqlite3_vfs*, sqlite3_filename zName, sqlite3_file*,
               int flags, int *pOutFlags);
  int (*xDelete)(sqlite3_vfs*, const char *zName, int syncDir);
  int (*xAccess)(sqlite3_vfs*, const char *zName, int flags, int *pResOut);
  int (*xFullPathname)(sqlite3_vfs*, const char *zName, int nOut, char *zOut);
  void *(*xDlOpen)(sqlite3_vfs*, const char *zFilename);
  void (*xDlError)(sqlite3_vfs*, int nByte, char *zErrMsg);
  void (*(*xDlSym)(sqlite3_vfs*,void*, const char *zSymbol))(void);
  void (*xDlClose)(sqlite3_vfs*, void*);
  int (*xRandomness)(sqlite3_vfs*, int nByte, char *zOut);
  int (*xSleep)(sqlite3_vfs*, int microseconds);
  int (*xCurrentTime)(sqlite3_vfs*, double*);
  int (*xGetLastError)(sqlite3_vfs*, int, char *);
  int (*xCurrentTimeInt64)(sqlite3_vfs*, sqlite3_int64*);
  int (*xSetSystemCall)(sqlite3_vfs*, const char *zName, sqlite3_syscall_ptr);
  sqlite3_syscall_ptr (*xGetSystemCall)(sqlite3_vfs*, const char *zName);
  const char *(*xNextSystemCall)(sqlite3_vfs*, const char *zName);
};
struct sqlite3_mem_methods {
  void *(*xMalloc)(int);         
  void (*xFree)(void*);          
  void *(*xRealloc)(void*,int);  
  int (*xSize)(void*);           
  int (*xRoundup)(int);          
  int (*xInit)(void*);           
  void (*xShutdown)(void*);      
  void *pAppData;                
};
struct sqlite3_module {
  int iVersion;
  int (*xCreate)(sqlite3*, void *pAux,
               int argc, const char *const*argv,
               sqlite3_vtab **ppVTab, char**);
  int (*xConnect)(sqlite3*, void *pAux,
               int argc, const char *const*argv,
               sqlite3_vtab **ppVTab, char**);
  int (*xBestIndex)(sqlite3_vtab *pVTab, sqlite3_index_info*);
  int (*xDisconnect)(sqlite3_vtab *pVTab);
  int (*xDestroy)(sqlite3_vtab *pVTab);
  int (*xOpen)(sqlite3_vtab *pVTab, sqlite3_vtab_cursor **ppCursor);
  int (*xClose)(sqlite3_vtab_cursor*);
  int (*xFilter)(sqlite3_vtab_cursor*, int idxNum, const char *idxStr,
                int argc, sqlite3_value **argv);
  int (*xNext)(sqlite3_vtab_cursor*);
  int (*xEof)(sqlite3_vtab_cursor*);
  int (*xColumn)(sqlite3_vtab_cursor*, sqlite3_context*, int);
  int (*xRowid)(sqlite3_vtab_cursor*, sqlite3_int64 *pRowid);
  int (*xUpdate)(sqlite3_vtab *, int, sqlite3_value **, sqlite3_int64 *);
  int (*xBegin)(sqlite3_vtab *pVTab);
  int (*xSync)(sqlite3_vtab *pVTab);
  int (*xCommit)(sqlite3_vtab *pVTab);
  int (*xRollback)(sqlite3_vtab *pVTab);
  int (*xFindFunction)(sqlite3_vtab *pVtab, int nArg, const char *zName,
                       void (**pxFunc)(sqlite3_context*,int,sqlite3_value**),
                       void **ppArg);
  int (*xRename)(sqlite3_vtab *pVtab, const char *zNew);
  int (*xSavepoint)(sqlite3_vtab *pVTab, int);
  int (*xRelease)(sqlite3_vtab *pVTab, int);
  int (*xRollbackTo)(sqlite3_vtab *pVTab, int);
  int (*xShadowName)(const char*);
  int (*xIntegrity)(sqlite3_vtab *pVTab, const char *zSchema,
                    const char *zTabName, int mFlags, char **pzErr);
};
struct sqlite3_index_info {
  int nConstraint;           
  struct sqlite3_index_constraint {
     int iColumn;              
     unsigned char op;         
     unsigned char usable;     
     int iTermOffset;          
  } *aConstraint;            
  int nOrderBy;              
  struct sqlite3_index_orderby {
     int iColumn;              
     unsigned char desc;       
  } *aOrderBy;               
  struct sqlite3_index_constraint_usage {
    int argvIndex;           
    unsigned char omit;      
  } *aConstraintUsage;
  int idxNum;                
  char *idxStr;              
  int needToFreeIdxStr;      
  int orderByConsumed;       
  double estimatedCost;           
  sqlite3_int64 estimatedRows;    
  int idxFlags;              
  sqlite3_uint64 colUsed;    
};
struct sqlite3_vtab {
  const sqlite3_module *pModule;  
  int nRef;                       
  char *zErrMsg;                  
};
struct sqlite3_vtab_cursor {
  sqlite3_vtab *pVtab;      
};
struct sqlite3_mutex_methods {
  int (*xMutexInit)(void);
  int (*xMutexEnd)(void);
  sqlite3_mutex *(*xMutexAlloc)(int);
  void (*xMutexFree)(sqlite3_mutex *);
  void (*xMutexEnter)(sqlite3_mutex *);
  int (*xMutexTry)(sqlite3_mutex *);
  void (*xMutexLeave)(sqlite3_mutex *);
  int (*xMutexHeld)(sqlite3_mutex *);
  int (*xMutexNotheld)(sqlite3_mutex *);
};
struct sqlite3_pcache_page {
  void *pBuf;        
  void *pExtra;      
};
struct sqlite3_pcache_methods2 {
  int iVersion;
  void *pArg;
  int (*xInit)(void*);
  void (*xShutdown)(void*);
  sqlite3_pcache *(*xCreate)(int szPage, int szExtra, int bPurgeable);
  void (*xCachesize)(sqlite3_pcache*, int nCachesize);
  int (*xPagecount)(sqlite3_pcache*);
  sqlite3_pcache_page *(*xFetch)(sqlite3_pcache*, unsigned key, int createFlag);
  void (*xUnpin)(sqlite3_pcache*, sqlite3_pcache_page*, int discard);
  void (*xRekey)(sqlite3_pcache*, sqlite3_pcache_page*,
      unsigned oldKey, unsigned newKey);
  void (*xTruncate)(sqlite3_pcache*, unsigned iLimit);
  void (*xDestroy)(sqlite3_pcache*);
  void (*xShrink)(sqlite3_pcache*);
};
struct sqlite3_pcache_methods {
  void *pArg;
  int (*xInit)(void*);
  void (*xShutdown)(void*);
  sqlite3_pcache *(*xCreate)(int szPage, int bPurgeable);
  void (*xCachesize)(sqlite3_pcache*, int nCachesize);
  int (*xPagecount)(sqlite3_pcache*);
  void *(*xFetch)(sqlite3_pcache*, unsigned key, int createFlag);
  void (*xUnpin)(sqlite3_pcache*, void*, int discard);
  void (*xRekey)(sqlite3_pcache*, void*, unsigned oldKey, unsigned newKey);
  void (*xTruncate)(sqlite3_pcache*, unsigned iLimit);
  void (*xDestroy)(sqlite3_pcache*);
};
struct sqlite3_rtree_geometry {
  void *pContext;                 
  int nParam;                     
  sqlite3_rtree_dbl *aParam;      
  void *pUser;                    
  void (*xDelUser)(void *);       
};
struct sqlite3_rtree_query_info {
  void *pContext;                   
  int nParam;                       
  sqlite3_rtree_dbl *aParam;        
  void *pUser;                      
  void (*xDelUser)(void*);          
  sqlite3_rtree_dbl *aCoord;        
  unsigned int *anQueue;            
  int nCoord;                       
  int iLevel;                       
  int mxLevel;                      
  sqlite3_int64 iRowid;             
  sqlite3_rtree_dbl rParentScore;   
  int eParentWithin;                
  int eWithin;                      
  sqlite3_rtree_dbl rScore;         
  sqlite3_value **apSqlParam;       
};
typedef struct sqlite3_snapshot {
  unsigned char hidden[48];
} sqlite3_snapshot;

/* the rest of the API (see src/hdgl_sqlite3.c for what each does here) */
SQLITE_API int sqlite3_value_numeric_type(sqlite3_value *v);
SQLITE_API int sqlite3_value_int(sqlite3_value *v);
SQLITE_API int sqlite3_value_subtype(sqlite3_value *v);
SQLITE_API int sqlite3_value_encoding(sqlite3_value *v);
SQLITE_API int sqlite3_value_frombind(sqlite3_value *v);
SQLITE_API int sqlite3_value_nochange(sqlite3_value *v);
SQLITE_API void *sqlite3_value_pointer(sqlite3_value *v, const char *type);
SQLITE_API sqlite3_value *sqlite3_value_dup(const sqlite3_value *v);
SQLITE_API void sqlite3_value_free(sqlite3_value *v);
SQLITE_API const void *sqlite3_value_text16(sqlite3_value *v);
SQLITE_API const void *sqlite3_value_text16le(sqlite3_value *v);
SQLITE_API const void *sqlite3_value_text16be(sqlite3_value *v);
SQLITE_API int sqlite3_value_bytes16(sqlite3_value *v);
SQLITE_API sqlite3_value *sqlite3_column_value(sqlite3_stmt *st, int i);
SQLITE_API const void *sqlite3_column_text16(sqlite3_stmt *st, int i);
SQLITE_API int sqlite3_column_bytes16(sqlite3_stmt *st, int i);
SQLITE_API const void *sqlite3_column_name16(sqlite3_stmt *st, int i);
SQLITE_API const void *sqlite3_column_decltype16(sqlite3_stmt *st, int i);
SQLITE_API const char *sqlite3_column_table_name(sqlite3_stmt *st, int i);
SQLITE_API const char *sqlite3_column_origin_name(sqlite3_stmt *st, int i);
SQLITE_API const char *sqlite3_column_database_name(sqlite3_stmt *st, int i);
SQLITE_API const void *sqlite3_column_table_name16(sqlite3_stmt *st, int i);
SQLITE_API const void *sqlite3_column_origin_name16(sqlite3_stmt *st, int i);
SQLITE_API const void *sqlite3_column_database_name16(sqlite3_stmt *st, int i);
SQLITE_API int sqlite3_bind_value(sqlite3_stmt *st, int i, const sqlite3_value *v);
SQLITE_API int sqlite3_bind_text16(sqlite3_stmt *st, int i, const void *s, int n, void (*d)(void *));
SQLITE_API int sqlite3_bind_zeroblob64(sqlite3_stmt *st, int i, sqlite3_uint64 n);
SQLITE_API int sqlite3_bind_pointer(sqlite3_stmt *st, int i, void *p, const char *type, void (*d)(void *));
SQLITE_API int sqlite3_transfer_bindings(sqlite3_stmt *from, sqlite3_stmt *to);
SQLITE_API int sqlite3_stmt_isexplain(sqlite3_stmt *st);
SQLITE_API int sqlite3_stmt_explain(sqlite3_stmt *st, int mode);
SQLITE_API int sqlite3_stmt_status(sqlite3_stmt *st, int op, int reset);
SQLITE_API int sqlite3_expired(sqlite3_stmt *st);
SQLITE_API int sqlite3_create_function(sqlite3 *db, const char *name, int n, int enc, void *app, void (*f)(sqlite3_context *, int, sqlite3_value **), void (*s)(sqlite3_context *, int, sqlite3_value **), void (*fin)(sqlite3_context *));
SQLITE_API int sqlite3_create_function16(sqlite3 *db, const void *name, int n, int enc, void *app, void (*f)(sqlite3_context *, int, sqlite3_value **), void (*s)(sqlite3_context *, int, sqlite3_value **), void (*fin)(sqlite3_context *));
SQLITE_API int sqlite3_overload_function(sqlite3 *db, const char *name, int n);
SQLITE_API int sqlite3_create_collation(sqlite3 *db, const char *name, int enc, void *arg, int (*cmp)(void *, int, const void *, int, const void *));
SQLITE_API int sqlite3_create_collation16(sqlite3 *db, const void *name, int enc, void *arg, int (*cmp)(void *, int, const void *, int, const void *));
SQLITE_API int sqlite3_collation_needed(sqlite3 *db, void *arg, void (*cb)(void *, sqlite3 *, int, const char *));
SQLITE_API int sqlite3_collation_needed16(sqlite3 *db, void *arg, void (*cb)(void *, sqlite3 *, int, const void *));
SQLITE_API int sqlite3_aggregate_count(sqlite3_context *c);
SQLITE_API void *sqlite3_get_auxdata(sqlite3_context *c, int arg);
SQLITE_API void sqlite3_set_auxdata(sqlite3_context *c, int arg, void *p, void (*d)(void *));
SQLITE_API void sqlite3_result_int(sqlite3_context *c, int x);
SQLITE_API void sqlite3_result_text64(sqlite3_context *c, const char *s, sqlite3_uint64 n, void (*d)(void *), unsigned char enc);
SQLITE_API void sqlite3_result_text16(sqlite3_context *c, const void *s, int n, void (*d)(void *));
SQLITE_API void sqlite3_result_text16le(sqlite3_context *c, const void *s, int n, void (*d)(void *));
SQLITE_API void sqlite3_result_text16be(sqlite3_context *c, const void *s, int n, void (*d)(void *));
SQLITE_API void sqlite3_result_error16(sqlite3_context *c, const void *m, int n);
SQLITE_API void sqlite3_result_error_code(sqlite3_context *c, int code);
SQLITE_API void sqlite3_result_blob64(sqlite3_context *c, const void *p, sqlite3_uint64 n, void (*d)(void *));
SQLITE_API void sqlite3_result_zeroblob(sqlite3_context *c, int n);
SQLITE_API int sqlite3_result_zeroblob64(sqlite3_context *c, sqlite3_uint64 n);
SQLITE_API void sqlite3_result_value(sqlite3_context *c, sqlite3_value *x);
SQLITE_API void sqlite3_result_pointer(sqlite3_context *c, void *p, const char *type, void (*d)(void *));
SQLITE_API void sqlite3_result_subtype(sqlite3_context *c, unsigned int t);
SQLITE_API int sqlite3_open16(const void *filename, sqlite3 **db);
SQLITE_API int sqlite3_prepare16_v3(sqlite3 *db, const void *sql, int nbyte, unsigned flags, sqlite3_stmt **st, const void **tail);
SQLITE_API int sqlite3_prepare16_v2(sqlite3 *db, const void *sql, int n, sqlite3_stmt **st, const void **tail);
SQLITE_API int sqlite3_prepare16(sqlite3 *db, const void *sql, int n, sqlite3_stmt **st, const void **tail);
SQLITE_API const void *sqlite3_errmsg16(sqlite3 *db);
SQLITE_API int sqlite3_complete16(const void *sql);
SQLITE_API void *sqlite3_commit_hook(sqlite3 *db, int (*cb)(void *), void *arg);
SQLITE_API void *sqlite3_rollback_hook(sqlite3 *db, void (*cb)(void *), void *arg);
SQLITE_API void *sqlite3_update_hook(sqlite3 *db, void (*cb)(void *, int, const char *, const char *, sqlite3_int64), void *arg);
SQLITE_API void *sqlite3_wal_hook(sqlite3 *db, int (*cb)(void *, sqlite3 *, const char *, int), void *arg);
SQLITE_API void *sqlite3_trace(sqlite3 *db, void (*cb)(void *, const char *), void *arg);
SQLITE_API void *sqlite3_profile(sqlite3 *db, void (*cb)(void *, const char *, sqlite3_uint64), void *arg);
SQLITE_API void *sqlite3_preupdate_hook(sqlite3 *db, void (*cb)(void *, sqlite3 *, int, const char *, const char *, sqlite3_int64, sqlite3_int64), void *arg);
SQLITE_API int sqlite3_preupdate_old(sqlite3 *db, int i, sqlite3_value **v);
SQLITE_API int sqlite3_preupdate_new(sqlite3 *db, int i, sqlite3_value **v);
SQLITE_API int sqlite3_preupdate_count(sqlite3 *db);
SQLITE_API int sqlite3_preupdate_depth(sqlite3 *db);
SQLITE_API int sqlite3_preupdate_blobwrite(sqlite3 *db);
SQLITE_API int sqlite3_unlock_notify(sqlite3 *db, void (*cb)(void **, int), void *arg);
SQLITE_API const char *sqlite3_db_name(sqlite3 *db, int n);
SQLITE_API int sqlite3_db_cacheflush(sqlite3 *db);
SQLITE_API int sqlite3_db_release_memory(sqlite3 *db);
SQLITE_API int sqlite3_db_status(sqlite3 *db, int op, int *cur, int *hi, int reset);
SQLITE_API void sqlite3_set_last_insert_rowid(sqlite3 *db, sqlite3_int64 v);
SQLITE_API int sqlite3_error_offset(sqlite3 *db);
SQLITE_API int sqlite3_system_errno(sqlite3 *db);
SQLITE_API int sqlite3_is_interrupted(sqlite3 *db);
SQLITE_API int sqlite3_wal_autocheckpoint(sqlite3 *db, int n);
SQLITE_API int sqlite3_wal_checkpoint_v2(sqlite3 *db, const char *name, int mode, int *log, int *ckpt);
SQLITE_API int sqlite3_wal_checkpoint(sqlite3 *db, const char *name);
SQLITE_API int sqlite3_autovacuum_pages(sqlite3 *db, unsigned int (*cb)(void *, const char *, unsigned, unsigned, unsigned), void *arg, void (*d)(void *));
SQLITE_API void *sqlite3_get_clientdata(sqlite3 *db, const char *name);
SQLITE_API int sqlite3_set_clientdata(sqlite3 *db, const char *name, void *p, void (*d)(void *));
SQLITE_API int sqlite3_table_column_metadata(sqlite3 *db, const char *dbname, const char *table, const char *column, const char **type, const char **coll, int *notnull, int *pk, int *autoinc);
SQLITE_API int sqlite3_get_table(sqlite3 *db, const char *sql, char ***res, int *nrow, int *ncol, char **errmsg);
SQLITE_API void sqlite3_free_table(char **res);
SQLITE_API const char *sqlite3_uri_parameter(const char *f, const char *key);
SQLITE_API const char *sqlite3_uri_key(const char *f, int n);
SQLITE_API int sqlite3_uri_boolean(const char *f, const char *key, int dflt);
SQLITE_API sqlite3_int64 sqlite3_uri_int64(const char *f, const char *key, sqlite3_int64 dflt);
SQLITE_API const char *sqlite3_filename_database(const char *f);
SQLITE_API const char *sqlite3_filename_journal(const char *f);
SQLITE_API const char *sqlite3_filename_wal(const char *f);
SQLITE_API const char *sqlite3_create_filename(const char *db, const char *journal, const char *wal, int n, const char **params);
SQLITE_API void sqlite3_free_filename(const char *f);
SQLITE_API void *sqlite3_database_file_object(const char *f);
SQLITE_API int sqlite3_config(int op, ...);
SQLITE_API int sqlite3_os_init(void);
SQLITE_API int sqlite3_os_end(void);
SQLITE_API int sqlite3_release_memory(int n);
SQLITE_API void sqlite3_thread_cleanup(void);
SQLITE_API int sqlite3_global_recover(void);
SQLITE_API int sqlite3_memory_alarm(void (*cb)(void *, sqlite3_int64, int), void *arg, sqlite3_int64 n);
SQLITE_API sqlite3_int64 sqlite3_memory_used(void);
SQLITE_API sqlite3_int64 sqlite3_memory_highwater(int reset);
SQLITE_API sqlite3_int64 sqlite3_soft_heap_limit64(sqlite3_int64 n);
SQLITE_API sqlite3_int64 sqlite3_hard_heap_limit64(sqlite3_int64 n);
SQLITE_API void sqlite3_soft_heap_limit(int n);
SQLITE_API int sqlite3_status64(int op, sqlite3_int64 *cur, sqlite3_int64 *hi, int reset);
SQLITE_API int sqlite3_status(int op, int *cur, int *hi, int reset);
SQLITE_API sqlite3_uint64 sqlite3_msize(void *p);
SQLITE_API const char *sqlite3_compileoption_get(int n);
SQLITE_API int sqlite3_compileoption_used(const char *name);
SQLITE_API int sqlite3_test_control(int op, ...);
SQLITE_API int sqlite3_auto_extension(void (*x)(void));
SQLITE_API int sqlite3_cancel_auto_extension(void (*x)(void));
SQLITE_API void sqlite3_reset_auto_extension(void);
SQLITE_API void sqlite3_log(int code, const char *fmt, ...);
#if defined(_WIN32)
SQLITE_API int sqlite3_win32_set_directory(unsigned long type, void *dir);
SQLITE_API int sqlite3_win32_set_directory8(unsigned long type, const char *dir);
SQLITE_API int sqlite3_win32_set_directory16(unsigned long type, const void *dir);
#endif
SQLITE_API void sqlite3_randomness(int n, void *p);
SQLITE_API sqlite3_mutex *sqlite3_mutex_alloc(int type);
SQLITE_API void sqlite3_mutex_free(sqlite3_mutex *m);
SQLITE_API void sqlite3_mutex_enter(sqlite3_mutex *m);
SQLITE_API int sqlite3_mutex_try(sqlite3_mutex *m);
SQLITE_API void sqlite3_mutex_leave(sqlite3_mutex *m);
SQLITE_API sqlite3_mutex *sqlite3_db_mutex(sqlite3 *db);
SQLITE_API sqlite3_str *sqlite3_str_new(sqlite3 *db);
SQLITE_API void sqlite3_str_vappendf(sqlite3_str *s, const char *fmt, va_list ap);
SQLITE_API void sqlite3_str_appendf(sqlite3_str *s, const char *fmt, ...);
SQLITE_API void sqlite3_str_append(sqlite3_str *s, const char *z, int n);
SQLITE_API void sqlite3_str_appendall(sqlite3_str *s, const char *z);
SQLITE_API void sqlite3_str_appendchar(sqlite3_str *s, int n, char c);
SQLITE_API void sqlite3_str_reset(sqlite3_str *s);
SQLITE_API char *sqlite3_str_finish(sqlite3_str *s);
SQLITE_API int sqlite3_str_errcode(sqlite3_str *s);
SQLITE_API int sqlite3_str_length(sqlite3_str *s);
SQLITE_API char *sqlite3_str_value(sqlite3_str *s);
SQLITE_API int sqlite3_strglob(const char *pat, const char *s);
SQLITE_API int sqlite3_strlike(const char *pat, const char *s, unsigned int esc);
SQLITE_API int sqlite3_keyword_count(void);
SQLITE_API int sqlite3_keyword_name(int i, const char **name, int *len);
SQLITE_API int sqlite3_keyword_check(const char *s, int n);
SQLITE_API int sqlite3_create_module(sqlite3 *db, const char *name, const sqlite3_module *m, void *aux);
SQLITE_API int sqlite3_create_module_v2(sqlite3 *db, const char *name, const sqlite3_module *m, void *aux, void (*d)(void *));
SQLITE_API int sqlite3_drop_modules(sqlite3 *db, const char **keep);
SQLITE_API int sqlite3_declare_vtab(sqlite3 *db, const char *sql);
SQLITE_API int sqlite3_vtab_config(sqlite3 *db, int op, ...);
SQLITE_API int sqlite3_vtab_on_conflict(sqlite3 *db);
SQLITE_API int sqlite3_vtab_nochange(sqlite3_context *c);
SQLITE_API const char *sqlite3_vtab_collation(sqlite3_index_info *info, int i);
SQLITE_API int sqlite3_vtab_distinct(sqlite3_index_info *info);
SQLITE_API int sqlite3_vtab_in(sqlite3_index_info *info, int i, int h);
SQLITE_API int sqlite3_vtab_in_first(sqlite3_value *v, sqlite3_value **out);
SQLITE_API int sqlite3_vtab_in_next(sqlite3_value *v, sqlite3_value **out);
SQLITE_API int sqlite3_vtab_rhs_value(sqlite3_index_info *info, int i, sqlite3_value **out);
SQLITE_API sqlite3_vfs *sqlite3_vfs_find(const char *name);
SQLITE_API int sqlite3_vfs_register(sqlite3_vfs *vfs, int dflt);
SQLITE_API int sqlite3_vfs_unregister(sqlite3_vfs *vfs);
SQLITE_API int sqlite3_rtree_geometry_callback(sqlite3 *db, const char *n, int (*cb)(void *, int, double *, int *), void *ctx);
SQLITE_API int sqlite3_rtree_query_callback(sqlite3 *db, const char *n, int (*cb)(void *), void *ctx, void (*d)(void *));
SQLITE_API int sqlite3_blob_reopen(sqlite3_blob *b, sqlite3_int64 row);

#ifdef __cplusplus
}
#endif
#endif
