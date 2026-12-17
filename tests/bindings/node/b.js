const Database = require(process.env.BSQ || 'better-sqlite3');
const db = new Database(process.argv[2]);
const show = (l, v) => console.log(`${l}: ${JSON.stringify(v)}`);
db.exec("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)");
const ins = db.prepare("INSERT INTO users (id, name, age, score) VALUES (@id, @name, @age, @score)");
show("insert", ins.run({ id: 1, name: "ann", age: 31, score: 2.5 }));
const many = db.transaction((rows) => { for (const r of rows) db.prepare("INSERT INTO users (name, age) VALUES (?, ?)").run(r[0], r[1]); });
many([["u0", 20], ["u1", 21], ["u2", 22]]);
const q = db.prepare("SELECT id, name, age, score FROM users ORDER BY id");
show("columns", q.columns().map(c => [c.name, c.type, c.table, c.column]));
show("all", q.all());
show("raw", db.prepare("SELECT id, name FROM users WHERE age > ?").raw().all(20));
show("get", db.prepare("SELECT COUNT(*) AS n FROM users").get());
show("pluck", db.prepare("SELECT name FROM users WHERE id = ?").pluck().get(2));
show("iterate", [...db.prepare("SELECT id FROM users ORDER BY id").pluck().iterate()]);
db.function("twice", (x) => x * 2);
show("udf", db.prepare("SELECT twice(age) AS t FROM users WHERE id = 1").pluck().get());
try { db.transaction(() => { db.prepare("DELETE FROM users").run(); throw new Error("x"); })(); } catch (e) {}
show("after rollback", db.prepare("SELECT COUNT(*) FROM users").pluck().get());
const outer = db.transaction(() => { db.prepare("INSERT INTO users (id, name) VALUES (50, 'kept')").run();
  try { db.transaction(() => { db.prepare("DELETE FROM users WHERE id = 1").run(); throw new Error("inner"); })(); } catch (e) {} });
outer();
show("nested", db.prepare("SELECT COUNT(*) FROM users").pluck().get());
try { ins.run({ id: 1, name: "dup", age: 1, score: 1 }); } catch (e) { show("dup", e.code); }
try { db.prepare("SELEC 1"); } catch (e) { show("bad", e.code); }
show("pragma", db.pragma("table_info(users)").map(r => [r.name, r.type, r.pk]));
show("user_version", db.pragma("user_version", { simple: true }));
db.close();
