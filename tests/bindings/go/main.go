package main

import (
	"database/sql"
	"encoding/json"
	"fmt"
	"os"

	sqlite3 "github.com/mattn/go-sqlite3"
)

func show(l string, v interface{}) { b, _ := json.Marshal(v); fmt.Printf("%s: %s\n", l, b) }

func main() {
	sql.Register("sqlite3_udf", &sqlite3.SQLiteDriver{ConnectHook: func(c *sqlite3.SQLiteConn) error {
		return c.RegisterFunc("twice", func(x int64) int64 { return x * 2 }, true)
	}})
	db, err := sql.Open("sqlite3_udf", os.Args[1])
	if err != nil { panic(err) }
	db.SetMaxOpenConns(1)
	must := func(_ sql.Result, err error) { if err != nil { panic(err) } }
	must(db.Exec("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, score REAL)"))
	r, err := db.Exec("INSERT INTO users (id, name, age, score) VALUES (?, ?, ?, ?)", 1, "ann", 31, 2.5)
	if err != nil { panic(err) }
	id, _ := r.LastInsertId(); n, _ := r.RowsAffected(); show("insert", []int64{id, n})
	tx, _ := db.Begin()
	st, _ := tx.Prepare("INSERT INTO users (name, age) VALUES (?, ?)")
	for i := 0; i < 5; i++ { if _, err := st.Exec(fmt.Sprintf("u%d", i), 20+i); err != nil { panic(err) } }
	st.Close(); tx.Commit()
	rows, _ := db.Query("SELECT id, name, age, score FROM users ORDER BY id")
	cols, _ := rows.Columns(); ct, _ := rows.ColumnTypes()
	var dt []string; for _, c := range ct { dt = append(dt, c.DatabaseTypeName()) }
	show("cols", cols); show("decl", dt)
	var all [][]interface{}
	for rows.Next() { var a int64; var b string; var c sql.NullInt64; var d sql.NullFloat64; rows.Scan(&a, &b, &c, &d); all = append(all, []interface{}{a, b, c.Int64, d.Float64, d.Valid}) }
	rows.Close(); show("rows", all)
	var cnt int; db.QueryRow("SELECT COUNT(*) FROM users WHERE age > ?", 21).Scan(&cnt); show("count", cnt)
	var tw int64; if err := db.QueryRow("SELECT twice(age) FROM users WHERE id = 1").Scan(&tw); err != nil { show("udf err", err.Error()) } else { show("udf", tw) }
	tx, _ = db.Begin(); tx.Exec("DELETE FROM users"); tx.Rollback()
	db.QueryRow("SELECT COUNT(*) FROM users").Scan(&cnt); show("after rollback", cnt)
	_, err = db.Exec("INSERT INTO users (id, name) VALUES (1, 'dup')")
	if e, ok := err.(sqlite3.Error); ok { show("dup", []int{int(e.Code), int(e.ExtendedCode)}) }
	_, err = db.Exec("SELEC 1"); show("bad sql is error", err != nil)
	var name string; db.QueryRow("SELECT name FROM users WHERE id = ?", 3).Scan(&name); show("one", name)
	db.Close()
}
