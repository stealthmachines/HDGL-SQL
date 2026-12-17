/*
 * test_sql.c — HDGL-SQL v0.5 SQL layer tests.  `make test-sql`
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

    /* prepared statements: fast key lane, scan filters, writes, plan rebuild after DROP/CREATE */
    {
        hdgl_stmt *st; char *err = NULL;
        checks++;
        if (hdgl_prepare(db, "SELECT name, age FROM users WHERE id = ?", &st, &err) != HDGL_OK || hdgl_bind_count(st) != 1) { printf("FAIL prepare: %s\n", err); fails++; }
        else {
            const char *want[] = { "alice2|32", "bob|28", "carol|45", "", "" };
            for (int i = 1; i <= 5; i++) {
                out[0] = '\0'; hdgl_bind_int(st, 1, i); hdgl_run(st, collect, NULL, NULL); checks++;
                if (strcmp(out, want[i - 1])) { printf("FAIL prepared pk %d: got %s\n", i, out); fails++; }
            }
            out[0] = '\0'; hdgl_bind_text(st, 1, "2", -1); hdgl_run(st, collect, NULL, NULL); checks++;
            if (strcmp(out, "bob|28")) { printf("FAIL prepared pk text bind: %s\n", out); fails++; }
            hdgl_finalize(st);
        }
        hdgl_prepare(db, "SELECT name FROM users WHERE age >= ?1 AND age < ?2 AND name != ?3 ORDER BY id", &st, NULL);
        hdgl_bind_int(st, 1, 28); hdgl_bind_int(st, 2, 46); hdgl_bind_text(st, 3, "carol", -1);
        out[0] = '\0'; hdgl_run(st, collect, NULL, NULL); checks++;
        if (strcmp(out, "alice2;bob")) { printf("FAIL prepared scan: %s\n", out); fails++; }
        hdgl_bind_null(st, 1);
        out[0] = '\0'; hdgl_run(st, collect, NULL, NULL); checks++;
        if (strcmp(out, "")) { printf("FAIL prepared NULL bind: %s\n", out); fails++; }
        hdgl_finalize(st);
        hdgl_prepare(db, "INSERT INTO users (name, age) VALUES (?, ?)", &st, NULL);
        hdgl_bind_text(st, 1, "gus", -1); hdgl_bind_int(st, 2, 9); hdgl_run(st, NULL, NULL, NULL);
        hdgl_bind_text(st, 1, "hal", -1); hdgl_bind_double(st, 2, 10.0); hdgl_run(st, NULL, NULL, NULL);
        hdgl_finalize(st);
        q(db, "SELECT name, age FROM users WHERE age < 11 AND age > 0 ORDER BY age", "gus|9;hal|10");
        q(db, "DELETE FROM users WHERE name IN ('gus', 'hal')", "");
        q(db, "CREATE TABLE tmp (k TEXT PRIMARY KEY, v)", "");
        q(db, "INSERT INTO tmp VALUES ('a', 1)", "");
        hdgl_prepare(db, "SELECT v FROM tmp WHERE k = ?", &st, NULL);
        hdgl_bind_text(st, 1, "a", -1);
        out[0] = '\0'; hdgl_run(st, collect, NULL, NULL); checks++;
        if (strcmp(out, "1")) { printf("FAIL prepared tmp: %s\n", out); fails++; }
        q(db, "DROP TABLE tmp; CREATE TABLE tmp (z, k TEXT PRIMARY KEY, v); INSERT INTO tmp VALUES (0, 'a', 2)", "");
        out[0] = '\0'; hdgl_run(st, collect, NULL, NULL); checks++;
        if (strcmp(out, "2")) { printf("FAIL prepared after DROP/CREATE: %s\n", out); fails++; }
        hdgl_finalize(st);
        q(db, "DROP TABLE tmp", "");
        qerr(db, "SELECT * FROM users WHERE id = ?", "hdgl_prepare");
    }

    /* insert lane (plain-literal INSERTs read straight off the text) and
       column snapshots (scans and joins) kept current across writes */
    {
        q(db, "CREATE TABLE cs (id INTEGER PRIMARY KEY, city TEXT, n INTEGER, r REAL)", "");
        q(db, "INSERT INTO cs VALUES (1,'oslo',5,1.5),(2,'rome',7,-0.25),(3,'oslo',9,2.0),(4,'it''s',1,NULL)", "");
        qerr(db, "INSERT INTO cs (id, city) VALUES (5, 'x'), (5, 'y')", "UNIQUE");   /* duplicate inside one statement: nothing written */
        q(db, "SELECT COUNT(*) FROM cs", "4");
        q(db, "SELECT r FROM cs WHERE id = 2", "-0.25");
        q(db, "SELECT city FROM cs WHERE id = 4", "it's");
        q(db, "SELECT COUNT(*), SUM(n) FROM cs WHERE n > 4 AND city = 'oslo'", "2|14");
        q(db, "UPDATE cs SET city = 'oslo' WHERE id = 2", "");
        q(db, "SELECT COUNT(*), SUM(n) FROM cs WHERE n > 4 AND city = 'oslo'", "3|21");
        q(db, "DELETE FROM cs WHERE id = 1", "");
        q(db, "SELECT COUNT(*), SUM(n) FROM cs WHERE n > 4 AND city = 'oslo'", "2|16");
        q(db, "INSERT INTO cs VALUES (1,'oslo',100,0.5)", "");
        q(db, "SELECT COUNT(*), SUM(n) FROM cs WHERE n > 4 AND city = 'oslo'", "3|116");
        q(db, "CREATE TABLE cp (id INTEGER PRIMARY KEY, owner INTEGER, v INTEGER)", "");
        q(db, "INSERT INTO cp VALUES (1,1,10),(2,2,20),(3,3,30),(4,9,40)", "");
        q(db, "SELECT cs.city, SUM(cp.v) FROM cp JOIN cs ON cs.id = cp.owner GROUP BY cs.city", "oslo|60");
        q(db, "UPDATE cs SET city = 'lima' WHERE id = 3", "");
        q(db, "SELECT cs.city, SUM(cp.v) FROM cp JOIN cs ON cs.id = cp.owner GROUP BY cs.city", "lima|30;oslo|30");
        q(db, "DROP TABLE cp; DROP TABLE cs", "");
    }


    /* exact integers: 64 bits while they fit, exact limbs past that (|v| < 2^4095), never a wrap */
    q(db, "SELECT 9223372036854775807 + 1, typeof(9223372036854775807 + 1)", "9223372036854775808|integer");
    q(db, "SELECT -9223372036854775808 - 1, 4611686018427387904 * 4", "-9223372036854775809|18446744073709551616");
    q(db, "SELECT (9223372036854775807 + 1) - 1, typeof((9223372036854775807 + 1) - 1)", "9223372036854775807|integer");
    q(db, "SELECT -(-9223372036854775808), abs(-9223372036854775808), -9223372036854775808 / -1", "9223372036854775808|9223372036854775808|9223372036854775808");
    q(db, "SELECT 340282366920938463463374607431768211456 / 3, 340282366920938463463374607431768211456 % 7, -340282366920938463463374607431768211456 / 7, -340282366920938463463374607431768211456 % 7", "113427455640312821154458202477256070485|4|-48611766702991209066196372490252601636|-4");
    q(db, "SELECT 99999999999999999999 * 99999999999999999999", "9999999999999999999800000000000000000001");
    q(db, "SELECT 18446744073709551616 > 18446744073709551615, 18446744073709551616 = 18446744073709551616.0, 18446744073709551617 > 18446744073709551616.0", "1|1|1");
    q(db, "SELECT 18446744073709551616 + 0.5, 18446744073709551616 / 2.0", "1.84467440737096e+19|9.22337203685478e+18");
    q(db, "SELECT length(100000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000 * 5), length(-100000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000 * 5)", "1233|1234");
    qerr(db, "SELECT 100000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000 * 10", "integer overflow");
    qerr(db, "SELECT 1000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000", "past 4096 bits");
    q(db, "CREATE TABLE big (id INTEGER PRIMARY KEY, g TEXT, v INTEGER)", "");
    q(db, "INSERT INTO big VALUES (1,'a',9223372036854775807),(2,'a',9223372036854775807),(3,'b','000340282366920938463463374607431768211456'),(4,'b',-340282366920938463463374607431768211456),(5,'c',7)", "");
    q(db, "SELECT typeof(v), v FROM big WHERE id = 3", "integer|340282366920938463463374607431768211456");
    q(db, "SELECT g, SUM(v), MIN(v), MAX(v) FROM big GROUP BY g", "a|18446744073709551614|9223372036854775807|9223372036854775807;b|0|-340282366920938463463374607431768211456|340282366920938463463374607431768211456;c|7|7|7");
    q(db, "SELECT SUM(v), AVG(v) FROM big WHERE g = 'a'", "18446744073709551614|9.22337203685478e+18");
    q(db, "SELECT id FROM big ORDER BY v DESC", "3;1;2;5;4");
    q(db, "SELECT id FROM big WHERE v = '340282366920938463463374607431768211456'", "3");
    q(db, "SELECT id FROM big WHERE v > 9223372036854775807", "3");
    q(db, "CREATE TABLE bigref (k INTEGER PRIMARY KEY, w INTEGER)", "");
    q(db, "INSERT INTO bigref VALUES (1, 340282366920938463463374607431768211456), (2, -340282366920938463463374607431768211456)", "");
    q(db, "SELECT big.id, bigref.k FROM big JOIN bigref ON big.v = bigref.w ORDER BY big.id", "3|1;4|2");
    q(db, "UPDATE big SET v = v * v WHERE id = 3", "");
    q(db, "SELECT v FROM big WHERE id = 3", "115792089237316195423570985008687907853269984665640564039457584007913129639936");
    qerr(db, "UPDATE big SET v = v * v * v * v * v * v * v * v * v * v * v * v * v * v * v * v WHERE id = 3", "integer overflow");
    q(db, "SELECT v FROM big WHERE id = 3", "115792089237316195423570985008687907853269984665640564039457584007913129639936");                      /* the failed statement wrote nothing */
    q(db, "CREATE TABLE bk (k INTEGER PRIMARY KEY, n TEXT)", "");
    q(db, "INSERT INTO bk VALUES (18446744073709551616, 'x')", "");
    q(db, "SELECT n FROM bk WHERE k = 18446744073709551616", "x");
    q(db, "SELECT n FROM bk WHERE k = '018446744073709551616'", "x");        /* the key column's affinity */
    q(db, "CREATE TABLE rw (id INTEGER PRIMARY KEY, n TEXT)", "");
    q(db, "INSERT INTO rw VALUES (9223372036854775807, 'a')", "");
    qerr(db, "INSERT INTO rw (n) VALUES ('b')", "no rowid after");             /* no wrap to negative rowids */
    {   /* the exact path checks itself: random sizes up to 600 digits a side */
        unsigned long r = 12345;
        static char sql[16384], a[700], b[700];
        for (int it = 0; it < 300; it++) {
            char *xs[2] = { a, b };
            for (int k = 0; k < 2; k++) {
                r = r * 6364136223846793005UL + 1442695040888963407UL;
                int nd = 1 + (int)((r >> 33) % 600), o = 0;
                if ((r >> 20) & 1) xs[k][o++] = '-';
                for (int d = 0; d < nd; d++) { r = r * 6364136223846793005UL + 1442695040888963407UL; xs[k][o++] = (char)('0' + (r >> 33) % 10); }
                if (xs[k][o - 1] == '0') xs[k][o - 1] = '7';        /* never zero */
                xs[k][o] = '\0';
            }
            snprintf(sql, sizeof sql, "SELECT ((%s) * (%s)) / (%s) = (%s), ((%s) / (%s)) * (%s) + (%s) %% (%s) = (%s), ((%s) + (%s)) - (%s) = (%s), -(-(%s)) = (%s)",
                     a, b, b, a, a, b, b, a, b, a, a, b, b, a, a, a);
            q(db, sql, "1|1|1|1");
        }
    }
    {
        hdgl_stmt *st = NULL; char *e = NULL;
        checks++;
        if (hdgl_prepare(db, "SELECT v, id FROM big WHERE id = 3", &st, &e) != HDGL_OK || hdgl_step(st) != HDGL_ROW) { printf("FAIL big prepare/step\\n"); fails++; }
        else {
            int len = 0; const char *t = hdgl_column_text(st, 0, &len);
            if (hdgl_column_type(st, 0) != HDGL_TEXT || hdgl_column_type(st, 1) != HDGL_INTEGER || !t || strcmp(t, "115792089237316195423570985008687907853269984665640564039457584007913129639936") ||
                hdgl_column_int(st, 0) != 9223372036854775807LL) { printf("FAIL big column calls: type %d text %s\\n", hdgl_column_type(st, 0), t ? t : "NULL"); fails++; }
        }
        hdgl_finalize(st); hdgl_free(e);
    }

    /* compound SELECT, subqueries in FROM, LIKE ... ESCAPE, CASE, CAST: answers taken from SQLite */
    q(db, "CREATE TABLE ca (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)", "");
    q(db, "CREATE TABLE cb (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)", "");
    q(db, "INSERT INTO ca (name, n) VALUES ('ann', 1), ('bob', 2), ('cy', 3), ('bob', 2)", "");
    q(db, "INSERT INTO cb (name, n) VALUES ('bob', 2), ('dee', 4), ('ann', 9)", "");
    q(db, "SELECT name FROM ca UNION SELECT name FROM cb", "ann;bob;cy;dee");
    q(db, "SELECT name FROM ca UNION ALL SELECT name FROM cb", "ann;bob;cy;bob;bob;dee;ann");
    q(db, "SELECT name, n FROM ca INTERSECT SELECT name, n FROM cb", "bob|2");
    q(db, "SELECT name FROM ca EXCEPT SELECT name FROM cb", "cy");
    q(db, "SELECT name, n FROM ca UNION SELECT name, n FROM cb ORDER BY n DESC, name", "ann|9;dee|4;cy|3;bob|2;ann|1");
    q(db, "SELECT name AS who FROM ca UNION ALL SELECT name FROM cb ORDER BY who LIMIT 3 OFFSET 1", "ann;bob;bob");
    q(db, "SELECT 'TABLE' UNION SELECT 'VIEW' UNION SELECT 'SYSTEM TABLE'", "SYSTEM TABLE;TABLE;VIEW");
    q(db, "SELECT * FROM (SELECT name, n * 10 AS t FROM ca WHERE n > 1) WHERE t < 30 ORDER BY name", "bob|20;bob|20");
    q(db, "SELECT q.name, COUNT(*) FROM (SELECT name FROM ca UNION ALL SELECT name FROM cb) AS q GROUP BY q.name ORDER BY 2 DESC, 1", "bob|3;ann|2;cy|1;dee|1");
    q(db, "SELECT x.name, cb.n FROM (SELECT DISTINCT name FROM ca) x JOIN cb ON cb.name = x.name ORDER BY x.name", "ann|9;bob|2");
    q(db, "SELECT name AS label FROM (SELECT name FROM ca) WHERE label LIKE 'b%'", "bob;bob");
    q(db, "SELECT 'a_b' LIKE 'a\\_b' ESCAPE '\\', 'axb' LIKE 'a\\_b' ESCAPE '\\', '10%' LIKE '10!%' ESCAPE '!', like('a%', 'abc'), like('x', NULL)", "1|0|1|1|NULL");
    q(db, "SELECT COUNT(*) FROM (SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 2)", "3");
    q(db, "SELECT id, CASE WHEN n > 2 THEN 'big' WHEN n = 1 THEN 'one' ELSE 'small' END FROM ca ORDER BY id", "1|one;2|small;3|big;4|small");
    q(db, "SELECT id, CASE name WHEN 'ann' THEN 1 WHEN 'bob' THEN 2 END FROM ca ORDER BY id", "1|1;2|2;3|NULL;4|2");
    q(db, "SELECT CASE 1 WHEN 1.0 THEN 'eq' ELSE 'ne' END, CASE NULL WHEN NULL THEN 'x' ELSE 'y' END, CASE WHEN 0 THEN 1 END", "eq|y|NULL");
    q(db, "SELECT SUM(CASE WHEN n > 1 THEN 1 ELSE 0 END) FROM ca", "3");
    q(db, "SELECT CAST('12abc' AS INTEGER), CAST(' 1.9' AS INTEGER), CAST('abc' AS INTEGER), CAST(-2.7 AS INTEGER), CAST('1e3' AS INTEGER)", "12|1|0|-2|1");
    q(db, "SELECT CAST('3.5x' AS REAL), CAST(7 AS REAL), CAST(12 AS TEXT), typeof(CAST(12 AS TEXT)), CAST('3.0' AS NUMERIC), typeof(CAST('3.0' AS NUMERIC)), CAST('5' AS VARCHAR(10))", "3.5|7.0|12|text|3|integer|5");
    qerr(db, "SELECT name FROM ca UNION SELECT name, n FROM cb", "do not have the same number of result columns");
    qerr(db, "SELECT name FROM ca UNION SELECT name FROM cb ORDER BY nope", "ORDER BY term does not match");
    qerr(db, "SELECT 'x' LIKE 'x' ESCAPE 'ab'", "ESCAPE expression must be a single character");

    /* reopen: everything comes back from the signed strand files */
    hdgl_close(db);
    if (hdgl_open(dir, "test-secret", &db) != HDGL_OK) { printf("reopen failed\n"); return 1; }
    q(db, "SELECT id, name, age FROM users", "1|alice2|32;2|bob|28;3|carol|45;10|dave|0;11|erin|0");
    q(db, "SELECT COUNT(*) FROM posts", "3");
    q(db, "SELECT COUNT(*) FROM session", "2");
    q(db, "SELECT v FROM big WHERE id = 3", "115792089237316195423570985008687907853269984665640564039457584007913129639936");                      /* exact digits in the row, back as the same integer */
    q(db, "SELECT SUM(v), typeof(SUM(v)) FROM big WHERE g = 'a'", "18446744073709551614|integer");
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
