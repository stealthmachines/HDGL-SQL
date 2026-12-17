const dir = process.argv[2];   // dist/wasm
const HDGLSQL = require(dir + '/hdgl-sqlite3.single.js');
HDGLSQL().then((M) => {
  const open = M.cwrap('sqlite3_open', 'number', ['string', 'number']);
  const exec = M.cwrap('sqlite3_exec', 'number', ['number', 'string', 'number', 'number', 'number']);
  const prep = M.cwrap('sqlite3_prepare_v2', 'number', ['number', 'string', 'number', 'number', 'number']);
  const step = M.cwrap('sqlite3_step', 'number', ['number']);
  const ccount = M.cwrap('sqlite3_column_count', 'number', ['number']);
  const ctext = M.cwrap('sqlite3_column_text', 'string', ['number', 'number']);
  const cname = M.cwrap('sqlite3_column_name', 'string', ['number', 'number']);
  const fin = M.cwrap('sqlite3_finalize', 'number', ['number']);
  const close = M.cwrap('sqlite3_close', 'number', ['number']);
  const errmsg = M.cwrap('sqlite3_errmsg', 'string', ['number']);
  const libv = M.cwrap('sqlite3_sourceid', 'string', []);
  console.log('lib:', libv());
  M.FS.mkdir('/data');
  const pp = M._malloc(8);
  function query(db, sql) {
    if (prep(db, sql, -1, pp, 0)) return 'ERR ' + errmsg(db);
    const st = M.getValue(pp, 'i32'); const out = [];
    while (step(st) === 100) { const r = []; for (let i = 0; i < ccount(st); i++) r.push(cname(st, i) + '=' + ctext(st, i)); out.push(r.join(',')); }
    fin(st); return out.join(' | ');
  }
  for (const pass of [1, 2]) {
    if (open('/data/shop', pp)) throw new Error('open');
    const db = M.getValue(pp, 'i32');
    if (pass === 1) {
      console.log('exec', exec(db, "CREATE TABLE p (id INTEGER PRIMARY KEY, name TEXT, price REAL); INSERT INTO p VALUES (1,'apple',0.5),(2,'pear',0.75); BEGIN; INSERT INTO p (name, price) VALUES ('fig', 2); COMMIT; PRAGMA user_version = 3;", 0, 0, 0));
    }
    console.log('pass', pass, query(db, 'SELECT id, name, price FROM p ORDER BY id'));
    console.log('pass', pass, query(db, 'SELECT SUM(price), COUNT(*), 99999999999999999999*99999999999999999999 AS big FROM p'));
    console.log('pass', pass, query(db, 'PRAGMA user_version'));
    close(db);
  }
  console.log('files', M.FS.readdir('/data/shop').filter(f => f[0] !== '.').join(' '));
});
