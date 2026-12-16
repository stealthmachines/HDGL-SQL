/*
 * test_sql.c — HDGL-SQL v0.3 SQL layer tests.  `make test-sql`
 */
#define _POSIX_C_SOURCE 200809L
#include "hdgl_sql.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0, checks = 0;
static char out[8192];

static int collect(void *u, int n, char **v, char **names) {
    (void)u; (void)names;
    size_t l = strlen(out);
    if (l) out[l++] = ';';
    for (int i = 0; i < n; i++) {
        l += (size_t)snprintf(out + l, sizeof out - l, "%s%s", i ? "|" : "", v[i] ? v[i] : "NULL");
    }
    out[l] = '\0';
    return 0;
}

static void q(hdgl_db *db, const char *sql, const char *expect) {
    char *err = NULL;
    out[0] = '\0';
    int rc = hdgl_exec(db, sql, collect, NULL, &err);
    checks++;
    if (rc != HDGL_OK) { printf("FAIL %s\n  error: %s\n", sql, err); fails++; hdgl_free(err); return; }
    if (expect && strcmp(out, expect)) { printf("FAIL %s\n  want: %s\n  got:  %s\n", sql, expect, out); fails++; }
}
static void qerr(hdgl_db *db, const char *sql, const char *msg_part) {
    char *err = NULL;
    out[0] = '\0';
    int rc = hdgl_exec(db, sql, collect, NULL, &err);
    checks++;
    if (rc == HDGL_OK || !err || !strstr(err, msg_part)) { printf("FAIL (expected error '%s') %s\n  got: %s\n", msg_part, sql, err ? err : "(ok)"); fails++; }
    hdgl_free(err);
}

int main(void) {
    const char *dir = "/tmp/hdglsql_test_sql";
    char cmd[256]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd)) { }
    setenv("HDGL_QUIET", "1", 1);
    hdgl_db *db;
    if (hdgl_open(dir, "test-secret", &db) != HDGL_OK) { printf("open failed\n"); return 1; }

    q(db, "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER DEFAULT 0)", "");
    q(db, "CREATE TABLE posts (id INTEGER PRIMARY KEY, owner INTEGER REFERENCES users, title TEXT, score REAL)", "");
    q(db, "CREATE TABLE IF NOT EXISTS users (x)", "");
    qerr(db, "CREATE TABLE users (x)", "already exists");
    q(db, "INSERT INTO users (name, age) VALUES ('alice', 31), ('bob', 27), ('carol', '45')", "");
    q(db, "INSERT INTO users (name) VALUES ('dave')", "");
    q(db, "SELECT * FROM users", "1|alice|31;2|bob|27;3|carol|45;4|dave|0");
    q(db, "SELECT typeof(age) FROM users WHERE id = 3", "integer");                 /* INTEGER affinity */
    q(db, "INSERT INTO posts (owner, title, score) VALUES (1,'hello',3.5),(1,'again',1),(2,'bob here',7),(9,'orphan',2)", "");
    q(db, "SELECT score FROM posts WHERE id = 2", "1.0");                          /* REAL stays REAL */

    /* joins: primary-key probe, parent (_phi = _parent) probe, hash join, LEFT JOIN */
    q(db, "SELECT u.name, p.title FROM posts p JOIN users u ON u.id = p.owner ORDER BY p.id", "alice|hello;alice|again;bob|bob here");
    q(db, "SELECT p.title, u.name FROM posts p JOIN users u ON u._phi = p._parent ORDER BY p.id", "hello|alice;again|alice;bob here|bob");
    q(db, "SELECT a.name, b.name FROM users a JOIN users b ON a.age = b.age - 4", "bob|alice");
    q(db, "SELECT u.name, COUNT(p.id) FROM users u LEFT JOIN posts p ON p.owner = u.id GROUP BY u.id", "alice|2;bob|1;carol|0;dave|0");
    q(db, "SELECT p.title FROM posts p LEFT JOIN users u ON u.id = p.owner WHERE u.id IS NULL", "orphan");

    /* where / expressions / functions */
    q(db, "SELECT name FROM users WHERE age BETWEEN 26 AND 40 AND name LIKE '%L%'", "alice");
    q(db, "SELECT name FROM users WHERE id IN (2, 4) ORDER BY name DESC", "dave;bob");
    q(db, "SELECT 1+2*3, 'a'||'b', 7/2, 7.0/2, 10 % 3, NULL IS NULL, 1/0", "7|ab|3|3.5|1|1|NULL");
    q(db, "SELECT UPPER(name), LENGTH(name), SUBSTR(name, 2, 3), COALESCE(NULL, 'x') FROM users WHERE id = 1", "ALICE|5|lic|x");
    q(db, "SELECT name FROM users ORDER BY age DESC LIMIT 2 OFFSET 1", "alice;bob");
    q(db, "SELECT DISTINCT owner FROM posts ORDER BY owner", "1;2;9");

    /* aggregates */
    q(db, "SELECT COUNT(*), SUM(age), MIN(name), MAX(age), AVG(age) FROM users", "4|103|alice|45|25.75");
    q(db, "SELECT owner, COUNT(*) c FROM posts GROUP BY owner HAVING c > 1", "1|2");
    q(db, "SELECT COUNT(*), SUM(score) FROM posts WHERE owner = 77", "0|NULL");

    /* update / delete / history / store columns */
    q(db, "UPDATE users SET age = age + 1 WHERE id = 2", "");
    if (hdgl_changes(db) != 1) { printf("FAIL changes after UPDATE = %d\n", hdgl_changes(db)); fails++; }
    q(db, "SELECT age FROM users WHERE id = 2", "28");
    q(db, "SELECT age, _deleted FROM users HISTORY WHERE id = 2", "27|0;28|0");
    q(db, "SELECT rowid, _key FROM users WHERE id = 2", "2|users/2");
    q(db, "SELECT _phi = PHI('users/2') FROM users WHERE id = 2", "1");
    q(db, "DELETE FROM posts WHERE title = 'orphan'", "");
    q(db, "SELECT COUNT(*) FROM posts", "3");
    q(db, "SELECT title, _deleted FROM posts HISTORY WHERE _key = 'posts/4'", "orphan|0;NULL|1");
    q(db, "UPDATE users SET id = 10 WHERE id = 4", "");
    q(db, "SELECT id, name FROM users WHERE id = 10", "10|dave");
    q(db, "SELECT COUNT(*) FROM users WHERE id = 4", "0");
    q(db, "INSERT INTO users (name) VALUES ('erin')", "");
    q(db, "SELECT id FROM users WHERE name = 'erin'", "11");
    q(db, "INSERT OR REPLACE INTO users (id, name, age) VALUES (1, 'alice2', 32)", "");
    q(db, "INSERT OR IGNORE INTO users (id, name) VALUES (1, 'nope')", "");
    q(db, "SELECT name, age FROM users WHERE id = 1", "alice2|32");

    /* constraint and parse errors, and nothing half-written */
    qerr(db, "INSERT INTO users (id, name) VALUES (50, 'x'), (2, 'dup')", "UNIQUE constraint failed");
    q(db, "SELECT COUNT(*) FROM users WHERE id = 50", "0");
    qerr(db, "INSERT INTO users (age) VALUES (3)", "NOT NULL constraint failed");
    qerr(db, "UPDATE users SET id = 2 WHERE id = 3", "UNIQUE constraint failed");
    qerr(db, "SELECT nope FROM users", "no such column");
    qerr(db, "SELECT * FROM users WHERE", "incomplete input");
    qerr(db, "SELEC 1", "syntax error");
    qerr(db, "INSERT INTO ghosts VALUES (1)", "no such table");
    qerr(db, "CREATE TABLE t2 (a REFERENCES users, b REFERENCES posts)", "one REFERENCES column");

    /* schemaless: raw records written with the v0.2 API are tables too */
    zchg_store_t *st = hdgl_store(db);
    zchg_store_put(st, "session:1", "session", NULL, "{\"user\":\"u1\",\"n\":5}", 19);
    zchg_store_put(st, "session:2", "session", NULL, "{\"user\":\"u2\",\"n\":7}", 19);
    q(db, "SELECT user, n FROM session ORDER BY n DESC", "u2|7;u1|5");
    q(db, "SELECT SUM(n) FROM session", "12");

    /* reopen: everything comes back from the signed strand files */
    hdgl_close(db);
    if (hdgl_open(dir, "test-secret", &db) != HDGL_OK) { printf("reopen failed\n"); return 1; }
    q(db, "SELECT id, name, age FROM users", "1|alice2|32;2|bob|28;3|carol|45;10|dave|0;11|erin|0");
    q(db, "SELECT COUNT(*) FROM posts", "3");
    q(db, "SELECT COUNT(*) FROM session", "2");
    q(db, "INSERT INTO users (name) VALUES ('fay')", "");
    q(db, "SELECT id FROM users WHERE name = 'fay'", "12");
    q(db, "DROP TABLE posts", "");
    q(db, "SELECT * FROM posts", "");      /* schemaless now and empty: no rows, no error */
    hdgl_close(db);

    /* wrong secret: every frame fails the phi-mix check, nothing loads */
    if (hdgl_open(dir, "wrong-secret", &db) != HDGL_OK) { printf("open failed\n"); return 1; }
    q(db, "SELECT COUNT(*) FROM users", "0");
    hdgl_close(db);

    if (system(cmd)) { }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
