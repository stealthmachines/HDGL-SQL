const path = process.env.SQLJS;   // directory holding sql-wasm.js + its .wasm
const init = require(path + '/sql-wasm.js');
const fs = require('fs');
const wasmName = 'sql-wasm.wasm';
init({ wasmBinary: fs.readFileSync(path + '/' + wasmName) }).then(SQL => {
  const db = new SQL.Database();
  db.run("CREATE TABLE fruit (id INTEGER PRIMARY KEY, name TEXT NOT NULL, price REAL, qty INTEGER DEFAULT 0)");
  db.run("INSERT INTO fruit (name, price, qty) VALUES (?, ?, ?), (?, ?, ?)", ['apple', 0.5, 10, 'pear', 0.75, 4]);
  const ins = db.prepare("INSERT INTO fruit (name, price, qty) VALUES ($n, $p, $q)");
  for (const [n, p, q] of [['fig', 2, 7], ['kiwi', 1.25, 0], ['lime', null, 3]]) ins.run({ $n: n, $p: p, $q: q });
  ins.free();
  console.log(JSON.stringify(db.exec("SELECT id, name, price, qty FROM fruit ORDER BY id")));
  const st = db.prepare("SELECT name, price * qty AS total FROM fruit WHERE qty > :m ORDER BY total DESC");
  st.bind({ ':m': 3 });
  while (st.step()) console.log(JSON.stringify(st.getAsObject()));
  st.free();
  db.create_function('twice', x => x * 2);
  console.log(JSON.stringify(db.exec("SELECT twice(qty) AS t, upper(name) FROM fruit WHERE id < 3")));
  db.run("BEGIN"); db.run("UPDATE fruit SET qty = qty + 1"); db.run("ROLLBACK");
  console.log(JSON.stringify(db.exec("SELECT SUM(qty), COUNT(*), AVG(price) FROM fruit")));
  db.run("DELETE FROM fruit WHERE price IS NULL");
  console.log('modified', db.getRowsModified());
  console.log(JSON.stringify(db.exec("SELECT name FROM sqlite_master WHERE type = 'table'")));
  try { db.exec("SELECT * FROM nope"); } catch (e) { console.log('error:', e.message); }
  const it = db.iterateStatements("SELECT 1 AS a; SELECT 'x' AS b");
  for (const s of it) { s.step(); console.log(JSON.stringify(s.getAsObject())); }
  const bytes = db.export();
  console.log('export is bytes:', bytes instanceof Uint8Array && bytes.length > 0);
  db.close();
  const db2 = new SQL.Database(bytes);
  console.log(JSON.stringify(db2.exec("SELECT name, qty FROM fruit ORDER BY name")));
  db2.run("INSERT INTO fruit (name, price, qty) VALUES ('plum', 3, 1)");
  console.log(JSON.stringify(db2.exec("SELECT COUNT(*) FROM fruit")));
  db2.close();
});
