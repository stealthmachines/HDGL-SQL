"""py_sqlite3_compat.py - Python's own sqlite3 module, run on HDGL-SQL.

Run it twice: once on the real SQLite library and once with HDGL-SQL's
libsqlite3.so.0 first on LD_LIBRARY_PATH (make test-sqlite3-py does both).
It prints what each step returns; the two outputs must be the same.
Usage: python3 py_sqlite3_compat.py <database path>
"""
import os, shutil, sqlite3, sys

path = sys.argv[1]
if os.path.isdir(path): shutil.rmtree(path)
elif os.path.exists(path): os.remove(path)

def show(label, v):
    print(f"{label}: {v!r}")

def attempt(label, fn):
    try:
        show(label, fn())
    except sqlite3.Error as e:
        print(f"{label}: {type(e).__name__}: {e}")

con = sqlite3.connect(path)
cur = con.cursor()
cur.execute("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)")
cur.execute("CREATE TABLE posts (pid INTEGER PRIMARY KEY, uid INTEGER REFERENCES users(id), body TEXT)")
cur.execute("INSERT INTO users VALUES (1, 'ann', 31, 2.5)")
show("lastrowid", cur.lastrowid)
show("rowcount", cur.rowcount)
cur.execute("INSERT INTO users (name, age) VALUES (?, ?)", ("bob", 25))
show("lastrowid auto", cur.lastrowid)
cur.execute("INSERT INTO users (id, name, age) VALUES (:id, :name, :age)", {"id": 10, "name": "it's \"q\"", "age": None})
cur.executemany("INSERT INTO users (id, name, age, score) VALUES (?, ?, ?, ?)",
                [(20 + i, f"user{i}", 20 + i, i / 4) for i in range(8)])
show("executemany rowcount", cur.rowcount)
con.commit()
show("all", con.execute("SELECT id, name, age, score FROM users ORDER BY id").fetchall())
show("description", [d[0] for d in con.execute("SELECT name, age FROM users WHERE id = 1").description])
show("one", con.execute("SELECT name FROM users WHERE id = ?", (2,)).fetchone())
show("none", con.execute("SELECT name FROM users WHERE id = ?", (999,)).fetchone())
show("types", [type(v).__name__ for v in con.execute("SELECT id, name, age, score FROM users WHERE id = 1").fetchone()])
show("null", con.execute("SELECT age FROM users WHERE id = 10").fetchone())
show("text round trip", con.execute("SELECT name FROM users WHERE id = 10").fetchone())
show("count", con.execute("SELECT COUNT(*) FROM users").fetchone())
show("where/order", con.execute("SELECT name FROM users WHERE age > ? ORDER BY age DESC LIMIT 3", (21,)).fetchall())
show("aggregate", con.execute("SELECT MIN(age), MAX(age), SUM(age) FROM users").fetchone())
cur.execute("UPDATE users SET age = age + 1 WHERE id >= 20")
show("update rowcount", cur.rowcount)
cur.execute("DELETE FROM users WHERE id = 27")
show("delete rowcount", cur.rowcount)
con.commit()
cur.execute("INSERT INTO posts VALUES (1, 1, 'hello'), (2, 1, 'again'), (3, 2, 'hi')")
show("join", con.execute("SELECT u.name, p.body FROM posts p JOIN users u ON u.id = p.uid ORDER BY p.pid").fetchall())
show("group", con.execute("SELECT uid, COUNT(*) FROM posts GROUP BY uid ORDER BY uid").fetchall())
con.commit()

# transactions: rollback undoes, commit keeps
cur.execute("INSERT INTO users (id, name) VALUES (100, 'temp')")
show("in transaction", con.in_transaction)
con.rollback()
show("after rollback", con.execute("SELECT COUNT(*) FROM users WHERE id = 100").fetchone())
show("in transaction after", con.in_transaction)
cur.execute("UPDATE users SET name = 'changed' WHERE id = 1")
cur.execute("DELETE FROM users WHERE id = 2")
con.rollback()
show("rollback update/delete", con.execute("SELECT id, name FROM users WHERE id IN (1, 2) ORDER BY id").fetchall())
with con:
    con.execute("INSERT INTO users (id, name) VALUES (101, 'ctx')")
show("context commit", con.execute("SELECT name FROM users WHERE id = 101").fetchone())
try:
    with con:
        con.execute("INSERT INTO users (id, name) VALUES (102, 'gone')")
        raise ValueError("boom")
except ValueError:
    pass
show("context rollback", con.execute("SELECT COUNT(*) FROM users WHERE id = 102").fetchone())

# errors map to the same exception classes
attempt("duplicate key", lambda: con.execute("INSERT INTO users (id, name) VALUES (1, 'x')"))
con.rollback()
attempt("not null", lambda: con.execute("INSERT INTO users (id) VALUES (500)"))
con.rollback()
attempt("no table", lambda: con.execute("INSERT INTO nosuch VALUES (1)"))
attempt("syntax", lambda: con.execute("SELEC 1"))
attempt("two statements", lambda: con.execute("SELECT 1; SELECT 2"))
attempt("wrong param count", lambda: con.execute("SELECT * FROM users WHERE id = ?", (1, 2)))

# scripts, Row factory, iteration, total_changes
con.executescript("""
    CREATE TABLE kv (k TEXT PRIMARY KEY, v TEXT);
    INSERT INTO kv VALUES ('a', '1');  -- a comment; with a semicolon
    INSERT INTO kv VALUES ('b', 'semi;colon');
    /* block */ INSERT INTO kv VALUES ('c', '3');
""")
show("script", con.execute("SELECT k, v FROM kv ORDER BY k").fetchall())
con.row_factory = sqlite3.Row
r = con.execute("SELECT k, v FROM kv WHERE k = 'b'").fetchone()
show("row factory", (r["k"], r["v"], r.keys()))
con.row_factory = None
show("iterate", [k for (k,) in con.execute("SELECT k FROM kv ORDER BY k")])
show("total_changes > 0", con.total_changes > 0)
show("unicode", con.execute("SELECT ?", ("café € 😀",)).fetchone())
show("float", con.execute("SELECT ? * 2", (1.25,)).fetchone())
show("big int", con.execute("SELECT ?", (2**62,)).fetchone())
con.close()

# a second connection sees what the first committed
con2 = sqlite3.connect(path)
show("reopen count", con2.execute("SELECT COUNT(*) FROM users").fetchone())
show("reopen kv", con2.execute("SELECT v FROM kv WHERE k = 'b'").fetchone())
con2.close()

mem = sqlite3.connect(":memory:")
mem.execute("CREATE TABLE t (a INTEGER PRIMARY KEY, b TEXT)")
mem.execute("INSERT INTO t VALUES (1, 'm')")
show(":memory:", mem.execute("SELECT * FROM t").fetchall())
mem.close()
for p in (() if os.environ.get("HDGL_KEEP") else (path,)):
    if os.path.isdir(p): shutil.rmtree(p)
    elif os.path.exists(p): os.remove(p)
print("done")
