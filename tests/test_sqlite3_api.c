/* test_sqlite3_api.c - a program written for the sqlite3 C API. Built twice:
 * against SQLite (-lsqlite3) and against HDGL-SQL's sqlite3 library; it prints
 * what each call returns, and the two outputs must be the same
 * (make test-sqlite3-c). Usage: test_sqlite3_api <database path> */
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>

/* the database path, gone: a file (SQLite) or a directory (HDGL-SQL) */
static void drop(const char *path) {
    DIR *d = opendir(path);
    char w[4200];
    if (!d) {
        unlink(path);
        snprintf(w, sizeof w, "%s-wal", path); unlink(w);
        snprintf(w, sizeof w, "%s-shm", path); unlink(w);
        snprintf(w, sizeof w, "%s-journal", path); unlink(w);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) { if (e->d_name[0] == '.') continue; snprintf(w, sizeof w, "%s/%s", path, e->d_name); unlink(w); }
    closedir(d); rmdir(path);
}

static int rows_cb(void *u, int n, char **v, char **names) {
    (void)u;
    printf("  exec row:");
    for (int i = 0; i < n; i++) printf(" %s=%s", names[i], v[i] ? v[i] : "NULL");
    printf("\n");
    return 0;
}
static void dump(sqlite3_stmt *st) {
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        printf("  row:");
        for (int i = 0; i < sqlite3_column_count(st); i++) {
            int t = sqlite3_column_type(st, i);
            if (t == SQLITE_NULL) printf(" NULL");
            else if (t == SQLITE_INTEGER) printf(" int:%lld", (long long)sqlite3_column_int64(st, i));
            else if (t == SQLITE_FLOAT) printf(" real:%g", sqlite3_column_double(st, i));
            else printf(" text:%s(%d)", sqlite3_column_text(st, i), sqlite3_column_bytes(st, i));
        }
        printf("\n");
    }
    printf("  step end: %d\n", rc);
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/tmp/hdgl_capi.db";
    sqlite3 *db; char *em = NULL;
    drop(path);
    printf("open: %d\n", sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL));
    printf("complete: %d %d %d\n", sqlite3_complete("SELECT 1;"), sqlite3_complete("SELECT 'a;"), sqlite3_complete("SELECT 1"));
    int rc = sqlite3_exec(db,
        "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL, n INTEGER, r REAL);"
        "INSERT INTO t VALUES (1, 'one', 10, 1.5);"
        "INSERT INTO t VALUES (2, 'two', NULL, NULL);", NULL, NULL, &em);
    printf("exec script: %d %s\n", rc, em ? em : "-"); sqlite3_free(em); em = NULL;
    rc = sqlite3_exec(db, "SELECT id, name, n FROM t ORDER BY id", rows_cb, NULL, &em);
    printf("exec select: %d\n", rc);

    /* prepare with a tail */
    const char *sql = "INSERT INTO t (name, n) VALUES (:name, @n); SELECT 1", *tail = NULL;
    sqlite3_stmt *st = NULL;
    rc = sqlite3_prepare_v2(db, sql, -1, &st, &tail);
    printf("prepare: %d tail: [%s] params: %d\n", rc, tail, sqlite3_bind_parameter_count(st));
    printf("names: %s %s idx: %d %d %d\n", sqlite3_bind_parameter_name(st, 1), sqlite3_bind_parameter_name(st, 2),
           sqlite3_bind_parameter_index(st, ":name"), sqlite3_bind_parameter_index(st, "@n"), sqlite3_bind_parameter_index(st, ":nope"));
    printf("readonly: %d columns: %d\n", sqlite3_stmt_readonly(st), sqlite3_column_count(st));
    for (int i = 0; i < 3; i++) {
        char nm[16]; snprintf(nm, sizeof nm, "row%d", i);
        sqlite3_bind_text(st, 1, nm, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, i * 7);
        printf("step: %d changes: %d rowid: %lld\n", sqlite3_step(st), sqlite3_changes(db), (long long)sqlite3_last_insert_rowid(db));
        sqlite3_reset(st);
    }
    printf("range: %d\n", sqlite3_bind_int(st, 3, 1));
    sqlite3_finalize(st);

    /* columns before the first step, types, reuse */
    rc = sqlite3_prepare_v2(db, "SELECT id, name, n, r FROM t WHERE id >= ? ORDER BY id", -1, &st, NULL);
    printf("select prepare: %d columns: %d", rc, sqlite3_column_count(st));
    for (int i = 0; i < sqlite3_column_count(st); i++) printf(" %s", sqlite3_column_name(st, i));
    printf(" readonly: %d\n", sqlite3_stmt_readonly(st));
    sqlite3_bind_int(st, 1, 2); dump(st);
    sqlite3_reset(st); sqlite3_bind_int(st, 1, 4); dump(st);
    printf("step after done (runs again): %d\n", sqlite3_step(st));
    sqlite3_finalize(st);

    /* errors */
    rc = sqlite3_prepare_v2(db, "INSERT INTO t (id, name) VALUES (1, 'dup')", -1, &st, NULL);
    rc = sqlite3_step(st);
    printf("duplicate: %d errcode: %d extended: %d\n", rc, sqlite3_errcode(db), sqlite3_extended_errcode(db));
    sqlite3_finalize(st);
    rc = sqlite3_prepare_v2(db, "INSERT INTO t (id) VALUES (50)", -1, &st, NULL);
    rc = sqlite3_step(st);
    printf("not null: %d extended: %d\n", rc, sqlite3_extended_errcode(db));
    sqlite3_finalize(st);
    rc = sqlite3_prepare_v2(db, "SELEC nope", -1, &st, NULL);
    printf("syntax: %d stmt: %s\n", rc, st ? "set" : "NULL");
    rc = sqlite3_prepare_v2(db, "   -- only a comment\n", -1, &st, &tail);
    printf("empty: %d stmt: %s tail at end: %d\n", rc, st ? "set" : "NULL", *tail == 0);

    /* transactions */
    printf("autocommit: %d\n", sqlite3_get_autocommit(db));
    sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
    printf("autocommit in BEGIN: %d\n", sqlite3_get_autocommit(db));
    sqlite3_exec(db, "INSERT INTO t (id, name) VALUES (100, 'temp'); UPDATE t SET name = 'x' WHERE id = 1; DELETE FROM t WHERE id = 2", NULL, NULL, NULL);
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    sqlite3_exec(db, "SELECT id, name FROM t WHERE id IN (1, 2, 100) ORDER BY id", rows_cb, NULL, NULL);
    sqlite3_exec(db, "BEGIN; INSERT INTO t (id, name) VALUES (200, 'kept'); COMMIT", NULL, NULL, NULL);
    sqlite3_exec(db, "SELECT COUNT(*) AS c FROM t", rows_cb, NULL, NULL);
    printf("total changes: %d\n", sqlite3_total_changes(db));
    char *m = sqlite3_mprintf("%s|%q|%Q|%Q|%d|%lld|%5.2f", "s", "it's", "x'y", (char *)NULL, 42, 1LL << 40, 3.14159);
    printf("mprintf: %s\n", m); sqlite3_free(m);

    /* close with a statement open */
    sqlite3_prepare_v2(db, "SELECT 1", -1, &st, NULL);
    printf("close busy: %d\n", sqlite3_close(db));
    sqlite3_finalize(st);
    printf("close: %d\n", sqlite3_close(db));

    /* reopen: the rows are there */
    sqlite3_open(path, &db);
    sqlite3_exec(db, "SELECT id, name FROM t ORDER BY id", rows_cb, NULL, NULL);
    printf("close: %d\n", sqlite3_close_v2(db));
    drop(path);
    return 0;
}
