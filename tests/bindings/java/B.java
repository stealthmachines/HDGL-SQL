import java.sql.*;
import java.util.*;
public class B {
  static void show(String l, Object v) { System.out.println(l + ": " + v); }
  public static void main(String[] a) throws Exception {
    Connection c = DriverManager.getConnection("jdbc:sqlite:" + a[0]);
    Statement s = c.createStatement();
    s.executeUpdate("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)");
    PreparedStatement p = c.prepareStatement("INSERT INTO users (id, name, age, score) VALUES (?, ?, ?, ?)");
    p.setInt(1, 1); p.setString(2, "ann"); p.setInt(3, 31); p.setDouble(4, 2.5); show("insert", p.executeUpdate());
    c.setAutoCommit(false);
    PreparedStatement q = c.prepareStatement("INSERT INTO users (name, age) VALUES (?, ?)");
    for (int i = 0; i < 5; i++) { q.setString(1, "u" + i); q.setInt(2, 20 + i); q.addBatch(); }
    show("batch", Arrays.toString(q.executeBatch())); c.commit(); c.setAutoCommit(true);
    ResultSet r = s.executeQuery("SELECT id, name, age, score FROM users ORDER BY id");
    ResultSetMetaData m = r.getMetaData(); List<String> cols = new ArrayList<>();
    for (int i = 1; i <= m.getColumnCount(); i++) cols.add(m.getColumnName(i) + ":" + m.getColumnTypeName(i) + ":" + m.getTableName(i));
    show("meta", cols);
    List<String> rows = new ArrayList<>();
    while (r.next()) { Object sc = r.getObject(4); rows.add(r.getLong(1) + "|" + r.getString(2) + "|" + r.getInt(3) + "|" + sc); }
    show("rows", rows);
    org.sqlite.Function.create(c, "twice", new org.sqlite.Function() { protected void xFunc() throws SQLException { result(value_long(0) * 2); } });
    r = s.executeQuery("SELECT twice(age) FROM users WHERE id = 1"); r.next(); show("udf", r.getLong(1));
    c.setAutoCommit(false); s.executeUpdate("DELETE FROM users"); c.rollback(); c.setAutoCommit(true);
    r = s.executeQuery("SELECT COUNT(*) FROM users"); r.next(); show("after rollback", r.getInt(1));
    c.setAutoCommit(false); Savepoint sp = c.setSavepoint("sp1"); s.executeUpdate("DELETE FROM users WHERE id = 1"); c.rollback(sp); c.commit(); c.setAutoCommit(true);
    r = s.executeQuery("SELECT COUNT(*) FROM users"); r.next(); show("after savepoint", r.getInt(1));
    try { s.executeUpdate("INSERT INTO users (id, name) VALUES (1, 'dup')"); } catch (SQLException e) { show("dup", e.getErrorCode()); }
    try { s.executeQuery("SELEC 1"); } catch (SQLException e) { show("bad", e.getErrorCode()); }
    DatabaseMetaData md = c.getMetaData();
    show("product", md.getDatabaseProductName());
    s.executeUpdate("CREATE TABLE posts (id INTEGER PRIMARY KEY, owner INTEGER REFERENCES users(id), title TEXT DEFAULT 'untitled')");
    dump("tables", md.getTables(null, null, "%", null));            /* the metadata calls GUI tools make */
    dump("table types", md.getTableTypes());
    dump("columns", md.getColumns(null, null, "posts", "%"));
    dump("primary key", md.getPrimaryKeys(null, null, "users"));
    dump("foreign keys", md.getImportedKeys(null, null, "posts"));
    c.close();
  }
  static void dump(String label, ResultSet r) throws SQLException {
    ResultSetMetaData m = r.getMetaData(); StringBuilder sb = new StringBuilder(label + ":");
    while (r.next()) { sb.append(" ["); for (int i = 1; i <= m.getColumnCount(); i++) { if (i > 1) sb.append(","); sb.append(m.getColumnLabel(i)).append("=").append(r.getString(i)); } sb.append("]"); }
    System.out.println(sb);
  }
}
