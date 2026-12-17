use rusqlite::{params, Connection, functions::FunctionFlags};
fn main() -> rusqlite::Result<()> {
    let path = std::env::args().nth(1).unwrap();
    let mut db = Connection::open(&path)?;
    db.execute("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)", [])?;
    db.execute("INSERT INTO users (id, name, age, score) VALUES (?1, ?2, ?3, ?4)", params![1, "ann", 31, 2.5])?;
    println!("rowid: {} changes: {}", db.last_insert_rowid(), db.changes());
    {
        let tx = db.transaction()?;
        {
            let mut st = tx.prepare_cached("INSERT INTO users (name, age) VALUES (:n, :a)")?;
            for i in 0..5 { st.execute(rusqlite::named_params!{":n": format!("u{i}"), ":a": 20 + i})?; }
        }
        tx.commit()?;
    }
    {
    let mut st = db.prepare("SELECT id, name, age, score FROM users ORDER BY id")?;
    let cols: Vec<String> = st.columns().iter().map(|c| format!("{}:{:?}", c.name(), c.decl_type())).collect();
    println!("cols: {:?}", cols);
    let rows: Vec<(i64, String, Option<i64>, Option<f64>)> = st.query_map([], |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?, r.get(3)?)))?.collect::<Result<_, _>>()?;
    println!("rows: {:?}", rows);
    }
    db.create_scalar_function("twice", 1, FunctionFlags::SQLITE_UTF8 | FunctionFlags::SQLITE_DETERMINISTIC, |ctx| { let x: i64 = ctx.get(0)?; Ok(x * 2) })?;
    let t: i64 = db.query_row("SELECT twice(age) FROM users WHERE id = 1", [], |r| r.get(0))?;
    println!("udf: {t}");
    {
        let tx = db.transaction()?;
        tx.execute("DELETE FROM users", [])?;
        tx.rollback()?;
    }
    let n: i64 = db.query_row("SELECT COUNT(*) FROM users", [], |r| r.get(0))?;
    println!("after rollback: {n}");
    {
        let mut tx = db.transaction()?;
        { let sp = tx.savepoint()?; sp.execute("DELETE FROM users WHERE id = 1", [])?; }   // dropped: rolled back
        tx.commit()?;
    }
    let n: i64 = db.query_row("SELECT COUNT(*) FROM users", [], |r| r.get(0))?;
    println!("after savepoint drop: {n}");
    match db.execute("INSERT INTO users (id, name) VALUES (1, 'dup')", []) {
        Err(rusqlite::Error::SqliteFailure(e, _)) => println!("dup: {:?} {}", e.code, e.extended_code),
        x => println!("dup: {:?}", x),
    }
    println!("bad: {}", db.execute("SELEC 1", []).is_err());
    let uv: i64 = db.pragma_query_value(None, "user_version", |r| r.get(0))?;
    println!("user_version: {uv}");
    Ok(())
}
