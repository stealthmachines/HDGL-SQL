require 'sqlite3'
require 'json'
path = ARGV[0]
def show(l, v) puts "#{l}: #{v.to_json}" end
db = SQLite3::Database.new(path)
db.execute("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)")
db.execute("INSERT INTO users (id, name, age, score) VALUES (?, ?, ?, ?)", [1, 'ann', 31, 2.5])
db.execute("INSERT INTO users (name, age) VALUES (:n, :a)", {"n" => "bob", "a" => 25})
show "last id", db.last_insert_row_id
show "changes", db.changes
db.transaction do
  st = db.prepare("INSERT INTO users (id, name, age) VALUES (?, ?, ?)")
  (10..14).each { |i| st.execute(i, "u#{i}", 20 + i) }
  st.close
end
show "rows", db.execute("SELECT id, name, age, score FROM users ORDER BY id")
db.results_as_hash = true
show "hash", db.execute("SELECT name, age FROM users WHERE id = 1")
db.results_as_hash = false
show "first value", db.get_first_value("SELECT COUNT(*) FROM users")
show "types", db.prepare("SELECT id, name, score FROM users").types
show "columns", db.prepare("SELECT id, name AS who FROM users").columns
db.create_function("twice", 1) { |f, x| f.result = x * 2 }
show "udf", db.get_first_value("SELECT twice(age) FROM users WHERE id = 1")
begin; db.execute("INSERT INTO users (id, name) VALUES (1, 'dup')"); rescue SQLite3::ConstraintException => e; show "dup", e.class.to_s; end
begin; db.execute("SELEC 1"); rescue SQLite3::SQLException => e; show "bad", e.class.to_s; end
db.execute("BEGIN"); db.execute("DELETE FROM users"); db.execute("ROLLBACK")
show "after rollback", db.get_first_value("SELECT COUNT(*) FROM users")
show "table_info", db.table_info("users").map { |r| [r["name"], r["type"], r["notnull"], r["pk"]] }
show "user_version", db.get_first_value("PRAGMA user_version")
db.execute("PRAGMA user_version = 7")
db.close
db = SQLite3::Database.new(path)
show "user_version reopen", db.get_first_value("PRAGMA user_version")
db.close
