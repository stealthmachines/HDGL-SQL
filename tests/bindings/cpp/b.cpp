#include <SQLiteCpp/SQLiteCpp.h>
#include <iostream>
int main(int, char **argv) {
    SQLite::Database db(argv[1], SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    db.exec("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)");
    SQLite::Statement ins(db, "INSERT INTO users (id, name, age, score) VALUES (?, ?, ?, ?)");
    ins.bind(1, 1); ins.bind(2, "ann"); ins.bind(3, 31); ins.bind(4, 2.5);
    std::cout << "inserted: " << ins.exec() << " rowid " << db.getLastInsertRowid() << "\n";
    {
        SQLite::Transaction tx(db);
        SQLite::Statement s(db, "INSERT INTO users (name, age) VALUES (:n, :a)");
        for (int i = 0; i < 5; i++) { s.bind(":n", "u" + std::to_string(i)); s.bind(":a", 20 + i); s.exec(); s.reset(); }
        tx.commit();
    }
    SQLite::Statement q(db, "SELECT id, name, age, score FROM users ORDER BY id");
    for (int i = 0; i < q.getColumnCount(); i++) std::cout << q.getColumnName(i) << ":" << q.getColumnDeclaredType(i) << " ";
    std::cout << "\n";
    while (q.executeStep()) std::cout << q.getColumn(0).getInt64() << "|" << q.getColumn(1).getText() << "|" << q.getColumn(2).getText() << "|" << q.getColumn(3).getText() << "\n";
    std::cout << "count: " << db.execAndGet("SELECT COUNT(*) FROM users").getInt() << "\n";
    std::cout << "table exists: " << db.tableExists("users") << " " << db.tableExists("nope") << "\n";
    try { SQLite::Transaction tx(db); db.exec("DELETE FROM users"); } catch (...) {}
    std::cout << "after implicit rollback: " << db.execAndGet("SELECT COUNT(*) FROM users").getInt() << "\n";
    try { db.exec("INSERT INTO users (id, name) VALUES (1, 'dup')"); } catch (SQLite::Exception &e) { std::cout << "dup: " << e.getErrorCode() << " " << e.getExtendedErrorCode() << "\n"; }
    try { db.exec("SELEC 1"); } catch (SQLite::Exception &) { std::cout << "bad: 1\n"; }
    return 0;
}
