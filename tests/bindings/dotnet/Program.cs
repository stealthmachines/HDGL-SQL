using Microsoft.Data.Sqlite;
using System.Text.Json;
SQLitePCL.raw.SetProvider(new SQLitePCL.SQLite3Provider_sqlite3());
void Show(string l, object v) => Console.WriteLine($"{l}: {JsonSerializer.Serialize(v)}");
using var db = new SqliteConnection($"Data Source={args[0]}");
db.Open();
var c = db.CreateCommand();
c.CommandText = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)"; c.ExecuteNonQuery();
c.CommandText = "INSERT INTO users (id, name, age, score) VALUES ($id, $name, $age, $score)";
c.Parameters.AddWithValue("$id", 1); c.Parameters.AddWithValue("$name", "ann"); c.Parameters.AddWithValue("$age", 31); c.Parameters.AddWithValue("$score", 2.5);
Show("inserted", c.ExecuteNonQuery());
using (var tx = db.BeginTransaction()) {
  var ins = db.CreateCommand(); ins.Transaction = tx; ins.CommandText = "INSERT INTO users (name, age) VALUES (@n, @a)";
  var pn = ins.Parameters.Add("@n", SqliteType.Text); var pa = ins.Parameters.Add("@a", SqliteType.Integer);
  for (int i = 0; i < 5; i++) { pn.Value = $"u{i}"; pa.Value = 20 + i; ins.ExecuteNonQuery(); }
  tx.Commit();
}
var q = db.CreateCommand(); q.CommandText = "SELECT id, name, age, score FROM users ORDER BY id";
using (var r = q.ExecuteReader()) {
  var names = new List<string>(); var types = new List<string>();
  for (int i = 0; i < r.FieldCount; i++) { names.Add(r.GetName(i)); types.Add(r.GetDataTypeName(i)); }
  Show("cols", names); Show("types", types);
  var rows = new List<object[]>();
  while (r.Read()) rows.Add(new object[] { r.GetInt64(0), r.GetString(1), r.IsDBNull(2) ? null : r.GetInt64(2), r.IsDBNull(3) ? null : r.GetDouble(3) });
  Show("rows", rows);
}
db.CreateFunction("twice", (long x) => x * 2);
q.CommandText = "SELECT twice(age) FROM users WHERE id = 1"; Show("udf", q.ExecuteScalar());
using (var tx = db.BeginTransaction()) { var d = db.CreateCommand(); d.Transaction = tx; d.CommandText = "DELETE FROM users"; d.ExecuteNonQuery(); tx.Rollback(); }
q.CommandText = "SELECT COUNT(*) FROM users"; Show("after rollback", q.ExecuteScalar());
using (var tx = db.BeginTransaction()) {
  tx.Save("sp1"); var d = db.CreateCommand(); d.Transaction = tx; d.CommandText = "DELETE FROM users WHERE id = 1"; d.ExecuteNonQuery(); tx.Rollback("sp1"); tx.Commit();
}
Show("after savepoint", q.ExecuteScalar());
try { var d = db.CreateCommand(); d.CommandText = "INSERT INTO users (id, name) VALUES (1, 'dup')"; d.ExecuteNonQuery(); }
catch (SqliteException e) { Show("dup", new[] { e.SqliteErrorCode, e.SqliteExtendedErrorCode }); }
try { var d = db.CreateCommand(); d.CommandText = "SELEC 1"; d.ExecuteNonQuery(); } catch (SqliteException) { Show("bad", true); }
Console.Error.WriteLine("lib " + db.ServerVersion);
