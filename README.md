# HDGL-SQL

HDGL-SQL is an embeddable storage engine — a compiled library (`libhdglsql.a` / `libhdglsql.so`) you link directly into your application, the same deployment model as SQLite, with a different storage architecture underneath.

It stores signed binary frames in append-only strand files, with deterministic key routing by phi-tau hash and EMA-based analog authority signaling.

**v0.6 (what is new since v0.5): Spiral8, a dual-spiral memory under the same files.**

- **S+ / S− tiering.** A row's body and decoded columns live in memory (S+) or only in its strand file (S−). Every record keeps its key, type, address, authority and deleted flag in memory and knows where its latest frame starts, so a body comes back with one read. Set a memory budget (`HDGL_HOT_BUDGET=64M`, or `zchg_store_set_hot_budget`) and **ECHO** contracts the S+ weight of every row, w ← w / φ, moving rows below 1/φ⁸ to S−; a row read again is boosted back (w ← 0.3 + 0.7 w). No budget is the default. See [Spiral8](#spiral8-s-s-tiering-trace_commit-cassini-epochs-v06).
- **TRACE_COMMIT checkpoint (`snap.hdgl`).** Close writes the index, type lists, strand signals and every table's column snapshot to `snap.hdgl`, bound to the last statement's sign. The next open checks and reads only the statements written after it, and the first query of a table takes its column snapshot back instead of decoding every row. 1 M rows: open + first `SELECT SUM` 1.5 s → 0.9 s.
- **Block marks.** Every 4 KiB block of every strand has an 8-byte mark under your secret, kept in `snap.hdgl`. A fast open does not reread old bytes; each block is checked the first time any of its bytes are read back, and a block that does not match makes the store refuse writes, as an altered byte does at a full open. `HDGL_VERIFY_ALL=1` still forces the full v0.5 open.
- **Cassini parity epochs.** One writer thread and any number of reader threads on one store, readers taking no lock (`zchg_store_share`, `zchg_store_get_copy`). The epoch is a Fibonacci pair (A, B); its parity is the sign of N = B² − AB − A² = ±1, which flips at each step. Checked under ThreadSanitizer.
- **Same files.** Strand files and `signs.hdgl` are byte for byte what v0.5 writes (the asm build still writes identical files). `snap.hdgl` is one extra file that v0.5 and the asm never open; a store v0.5 wrote to after v0.6 opens fast, checking only what v0.5 added.

**v0.5 (what was new since v0.4): it goes wherever SQLite goes.**

- **Every common SQLite binding runs on it, checked against real SQLite.** Python `sqlite3`, C, C++ (SQLiteCpp), PHP (`SQLite3` and `PDO_SQLITE`), Ruby (`sqlite3` gem), Go (`mattn/go-sqlite3`), Rust (`rusqlite`), .NET (`Microsoft.Data.Sqlite`), Java/Kotlin (`sqlite-jdbc`, including the metadata calls GUI tools use), Node (`better-sqlite3`) and the browser (`sql.js`): each one runs the same script on SQLite and on HDGL-SQL, and the output is the same line for line. `sh tests/bindings/run.sh` repeats it. See [Universality](#universality-bindings-exe-elf-wasm).
- **All 287 functions of the sqlite3 C API** (the same set the system `libsqlite3.so.0` exports), with SQLite's real `sqlite3.h` shapes and constants, so bindings compile and load unchanged.
- **One-file build:** `make amalgamation` writes `dist/amalgamation/sqlite3.c` + `sqlite3.h`. Anything that compiles SQLite from its one file (better-sqlite3, rusqlite `bundled`, SQLiteCpp, sql.js) compiles HDGL-SQL instead.
- **exe and elf:** `make elf` (static Linux x86-64 `hdglsql` + `libsqlite3.so.0`), `make elf-arm64`, `make windows` (`hdglsql.exe`, `sqlite3.dll` exporting the same functions, needing only `KERNEL32` and `msvcrt`), `make wasm` (`hdgl-sqlite3.wasm`), `make sqljs` (sql.js on HDGL-SQL). A small port layer (`include/hdgl_port.h`) is the only OS-specific code.
- **More SQL:** `UNION` / `UNION ALL` / `INTERSECT` / `EXCEPT`, subqueries in `FROM`, `CASE`, `CAST`, `LIKE ... ESCAPE`, `SAVEPOINT` / `RELEASE` / `ROLLBACK TO`, `BEGIN DEFERRED|IMMEDIATE|EXCLUSIVE`, `sqlite_master` / `sqlite_schema`, and the functions `iif nullif quote char instr replace trim ltrim rtrim unicode hex sign like random last_insert_rowid changes total_changes`.
- **PRAGMA** answered the way bindings expect: `table_info`, `table_xinfo`, `table_list`, `foreign_key_list`, `database_list`, `integrity_check`, `user_version` and `application_id` (kept in the store, signed like any row), `foreign_keys`, and the rest accepted and echoed.
- **User functions** (`sqlite3_create_function`, scalar) work in every binding above.
- Same on-disk format and signs as v0.4: a v0.4 store opens in v0.5 as it is.

**v0.4 (what is new since the v0.3 branch):**

- **One sign per statement** replaces v0.3's one seal. Every statement gets one 20-byte sign over exactly the bytes it wrote, chained to the sign before it, in `signs.hdgl`. See [One sign per statement](#one-sign-per-statement).
- **The Mersenne prime is gone.** The sign is built only from the ℤ[φ] ladder mod 2⁶⁴ (`SCALE_PHI`, φ carried, never computed) and an add-rotate-xor fold: no multiply, no prime modulus, no third-party algorithm anywhere. 64-byte statements sign at 7.6 M/s (the v0.3 seal's mix ran 1.0–1.3 M/s); 1 MiB at 1.36 GB/s (was 0.36–0.5).
- **Exact integers.** Integers stay 64-bit while they fit, become exact limbs past that (up to 4096 bits), and never wrap. Values are kept exact and turned into decimal only when written or shown. See [Exact integers](#exact-integers-no-wrap-no-early-conversion).
- **Prepared statements in the asm** (`prepare` / `bind` / `step` / `column` / `reset` / `finalize`, the sqlite3 shape), hosted and bare metal.
- **The `sqlite3` C API** on HDGL-SQL: `make sqlite3` builds a `libsqlite3.so.0` drop-in, and Python's `sqlite3` module and C programs run on it unchanged. See [SQLite Compatibility](#sqlite-compatibility-the-sqlite3-c-api).
- **Our own in-memory hash.** The SQL layer's and the asm's lookup tables hash with the ℤ[φ] ladder and fold.
- **`ROLLBACK`**, a rowid that stops at 2⁶³ − 1 with an error instead of wrapping, and a `REFERENCES` key longer than 1024 bytes meaning "no parent" in both builds.
- **Stores:** v0.3-branch stores (one seal) open in v0.4 after `hdgl_resign`. See [Moving an older store to v0.4](#moving-an-older-store-to-v04).

**SQL (since v0.3):** a SQL front end and a `sqlite3`-style shell on top of the strand store, and drops OpenSSL. Tables, rows, primary keys, joins, `WHERE` / `GROUP BY` / `ORDER BY`, `UPDATE`, `DELETE`, plus things the strand store gives for free: every past version of every row (`HISTORY`), lattice-parent joins, and per-row phi address / strand / authority columns. Pure C, no third-party code in the library.

**One sign per statement (v0.4):** frames no longer carry a signature each. Every statement gets one 20-byte sign over exactly the bytes it wrote, chained to the sign of the statement before it, appended to `signs.hdgl`. It is built only from the ℤ[φ] ladder mod 2⁶⁴ (`SCALE_PHI`) and an add-rotate-xor fold: no multiply, no prime modulus, no third-party algorithm anywhere. One altered byte anywhere, a reordered or dropped statement, or a wrong secret, and nothing loads (v0.6: after an open from `snap.hdgl`, an altered byte before the snapshot is caught by its block mark when that block is first read, and writes are refused). See [One sign per statement](#one-sign-per-statement).

**Hand-written asm (v0.3):** the store core and a SQL subset also exist as one hand-written x86-64 NASM file, built two ways: hosted on Linux (no libc), where it writes byte-for-byte the same files as the C build, and bare metal inside [hdgl_router64](https://github.com/stealthmachines/hdgl_router64), where the database lives in disk sectors and is reached from the router's serial shell. See [asm](#hand-written-asm-hosted-and-bare-metal).

**v0.2 added:** arbitrary strand count (8–256, power-of-2), a dynamic growing index (up to 16 M slots), shard-aware multi-node routing, and per-store write buffers with no static globals.

## v0.6 in one minute

```bash
make shell
./hdglsql -key my-secret ./mydb
```

```
HDGL-SQL v0.6  store ./mydb  (8 strands, signed)
hdglsql> CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER DEFAULT 0);
hdglsql> CREATE TABLE posts (id INTEGER PRIMARY KEY, owner INTEGER REFERENCES users, title TEXT, score REAL);
hdglsql> INSERT INTO users (name, age) VALUES ('alice', 31), ('bob', 27), ('carol', 45);
hdglsql> INSERT INTO posts (owner, title, score) VALUES (1, 'hello', 3.5), (1, 'again', 1), (2, 'bob here', 7);
hdglsql> SELECT u.name, COUNT(p.id) AS n, SUM(p.score) AS total
   ...>   FROM users u LEFT JOIN posts p ON p.owner = u.id
   ...>   GROUP BY u.name ORDER BY n DESC;
┌───────┬───┬───────┐
│ name  │ n │ total │
├───────┼───┼───────┤
│ alice │ 2 │   4.5 │
│ bob   │ 1 │   7.0 │
│ carol │ 0 │       │
└───────┴───┴───────┘
hdglsql> UPDATE users SET age = age + 1 WHERE id = 2;
hdglsql> SELECT age, _ts FROM users HISTORY WHERE id = 2;      -- every version, oldest first
hdglsql> SELECT p.title, u.name FROM posts p JOIN users u ON u._phi = p._parent;   -- lattice-parent join
```

Dot commands: `.tables` `.schema` `.mode list|column|box|json|csv|line` `.headers` `.timer on` `.signals` `.read FILE` `.quit`. One-shot use: `./hdglsql -key k ./mydb "SELECT COUNT(*) FROM users"`. The secret can also come from `HDGL_SECRET`; with neither, frames are written unsigned (the shell says so).

From C, the API has the same shape as `sqlite3_exec`:

```c
#include "hdgl_sql.h"

static int row(void *u, int n, char **vals, char **names) {
    for (int i = 0; i < n; i++) printf("%s=%s ", names[i], vals[i] ? vals[i] : "NULL");
    printf("\n");
    return 0;                      /* non-zero stops the query */
}

hdgl_db *db;
char *err = NULL;
hdgl_open("./mydb", "my-secret", &db);
if (hdgl_exec(db, "SELECT name, age FROM users WHERE id = 1", row, NULL, &err) != HDGL_OK) {
    fprintf(stderr, "%s\n", err); hdgl_free(err);
}
hdgl_close(db);
```

Prepared statements are the fast lane: parse once, bind, run many times.

```c
hdgl_stmt *st;
hdgl_prepare(db, "SELECT name, age FROM users WHERE id = ?", &st, &err);
for (int id = 1; id <= 1000; id++) {
    hdgl_bind_int(st, 1, id);          /* also hdgl_bind_text / _double / _null; ?N for numbered */
    hdgl_run(st, row, NULL, &err);
}
hdgl_finalize(st);
```

`hdgl_wrap(&store, &db)` puts SQL on a `zchg_store_t` you already opened; `hdgl_store(db)` hands back the raw store for `put/get/scan/signals`.

## How SQL maps onto the strand store

v0.2 already had the pieces; v0.3 gave them SQL names. Nothing below is a second storage engine — every SQL row is an ordinary strand-store record.

| SQL | Strand store |
|-----|--------------|
| table `t` | `record_type = "t"` |
| row | latest frame for a key |
| primary key value `7` | key `"t/7"` → phi-tau address → O(1) index slot |
| columns | fields of the record's JSON payload |
| `REFERENCES u` (one per table) | `lattice_ref` = phi address of `u/<value>`: the row's lattice parent, so `zchg_store_scan_ref` still works |
| `SELECT * FROM t` | the table's row list (`zchg_store_type_rows`) |
| `DELETE` | a tombstone frame; older frames stay on disk |
| table definitions | records of type `__schema` (`SELECT * FROM __schema`) |

Tables with no `CREATE TABLE` still work: any `record_type` written with the raw API can be queried, and its columns are its JSON fields. Rows written by v0.2 carry no key in their frame, so SQL can read them but `UPDATE`/`DELETE` need the key (re-put them through the C API).

Every row also has these read-only columns: `rowid`, `_key`, `_phi` (16-hex phi address), `_parent` (lattice_ref), `_strand`, `_authority` (EMA), `_ts` (ms), `_type`, `_payload` (raw JSON), and in `HISTORY` queries `_deleted`.

## SQL dialect (v0.6)

```
CREATE TABLE [IF NOT EXISTS] t (col [type] [PRIMARY KEY] [NOT NULL] [DEFAULT lit] [REFERENCES u], ...
                                [, PRIMARY KEY (col)] [, FOREIGN KEY (col) REFERENCES u])
DROP TABLE [IF EXISTS] t
INSERT [OR REPLACE | OR IGNORE] INTO t [(cols)] VALUES (...), (...)
SELECT [DISTINCT] cols FROM t [AS a] [HISTORY] | ( SELECT ... ) [AS a]
       [[LEFT] JOIN u [AS b] ON expr | , u] ...
       [WHERE expr] [GROUP BY expr, ...] [HAVING expr]
  [ UNION [ALL] | INTERSECT | EXCEPT  SELECT ... ] ...
       [ORDER BY expr [ASC|DESC], ...] [LIMIT n [OFFSET m]]
UPDATE t SET col = expr, ... [WHERE expr]
DELETE FROM t [WHERE expr]
BEGIN [DEFERRED | IMMEDIATE | EXCLUSIVE] [TRANSACTION] / COMMIT / ROLLBACK
SAVEPOINT name / RELEASE [SAVEPOINT] name / ROLLBACK [TRANSACTION] TO [SAVEPOINT] name
```

Expressions: literals, columns, `+ - * / % ||`, `= == != <> < <= > >=`, `AND OR NOT`, `IS [NOT] NULL`, `IS [NOT]`, `[NOT] LIKE [ESCAPE c]`, `[NOT] IN (...)`, `[NOT] BETWEEN`, `CASE [x] WHEN ... THEN ... [ELSE ...] END`, `CAST(x AS type)`. Functions: `LOWER UPPER LENGTH ABS ROUND SUBSTR COALESCE IFNULL IIF NULLIF TYPEOF MIN MAX QUOTE CHAR INSTR REPLACE TRIM LTRIM RTRIM UNICODE HEX SIGN LIKE RANDOM LAST_INSERT_ROWID CHANGES TOTAL_CHANGES` (scalar) and `PHI(text)` (the phi address of a key). Aggregates: `COUNT(*) COUNT SUM AVG MIN MAX TOTAL`. `sqlite_master` / `sqlite_schema` list the tables in SQLite's columns (`type name tbl_name rootpage sql`).

Compound `SELECT`s and subqueries in `FROM` work the way SQLite's do: each part runs as its own `SELECT`, the parts combine left to right, `UNION` / `INTERSECT` / `EXCEPT` give each row once (in sorted order when there is no `ORDER BY`), and a compound's `ORDER BY` names a result column by number or name. A subquery in `FROM` is run first; its rows then act as a table with exactly its columns (`*` included, even when it has no rows). Its answers are checked against SQLite in `make test-sql`. These are C-build features; the asm subset does not parse them.

Behaviour follows SQLite where it is cheap to: column type affinity (`INTEGER` columns turn `'45'` into `45`, `REAL` keeps `1.0`), three-valued NULL logic, integer division, NULL on divide by zero, auto-assigned integer primary keys, select-list aliases usable in `WHERE`/`GROUP BY`/`HAVING`/`ORDER BY`, plain scans come out in primary-key order, `GROUP BY` output sorted by the group terms. A multi-row `INSERT` checks every row before writing any.

### Exact integers (no wrap, no early conversion)

An integer stays a plain 64-bit value while it fits. When an add, subtract, multiply, negate or `ABS` carries out of the 64 bits, the value widens to exact limbs (two's complement 64-bit words, as few as hold it) instead of wrapping: `SELECT 9223372036854775807 + 1` is `9223372036854775808`, `4611686018427387904 * 4` is `18446744073709551616`, and a result that fits again narrows back to 64 bits. The exact range is |v| < 2⁴⁰⁹⁵ (4096 bits); a result past it is an `integer overflow` error and the statement writes nothing. A literal past it is an error too.

- **Nothing converts on the way.** Add and subtract are add-with-carry chains over the limbs in use; multiply is shift-and-add and divide shift-and-subtract (no multiply instruction on the wide path); compares are exact, also against a `REAL` (`18446744073709551617 > 18446744073709551616.0` is true).
- **It turns into something else only when asked.** Into decimal when it is shown or written into a row (double dabble: shifts and adds), so the row holds its exact digits and reads back as the same integer. Into a float only when a `REAL` is asked for: `AVG`, `TOTAL`, a `REAL` operand or a `REAL` column, rounded once, to nearest.
- **`SUM` carries lazily.** Integers add into a 128-bit running sum (the carry goes to the next word and stays there); wider values add their words as they stand, and the carry ripples only as far as it goes. The total is put together once, at the end. A sum never overflows into a float or an error while the total itself is in range.
- **Everywhere a value goes:** `typeof` says `integer`; `ORDER BY`, `MIN`/`MAX`, `GROUP BY`, `DISTINCT` and hash joins see the exact value; `INTEGER`/`NUMERIC` columns take `'000340282366920938463463374607431768211456'` as the number; a primary key past 64 bits is a text key made of its digits; `WHERE pk = '00012'` finds row 12 (the key column's affinity, as SQLite). Through `hdgl_column_*` and the sqlite3 API such a value reports `TEXT` with its exact digits (the 64-bit calls hold it at the end of their range, the double call gives the nearest double).
- **Rowids never wrap either:** with a row at 9223372036854775807, an `INSERT` that needs a new rowid is an error ("give the key") instead of handing out a negative one.
- **Cost:** the 64-bit path is unchanged (one overflow flag check). On the wide path, `SUM` over 200 k values of ~100 bits takes 5.6 ms against 3.6 ms for 64-bit values, and `SUM(b * 3 + 1)` 40 ms against 10 ms.

`make test-sql` checks the exact path against itself on 300 random pairs up to 600 digits a side (`(a*b)/b = a`, `(a/b)*b + a%b = a`, `(a+b)-b = a`, `-(-a) = a`), plus the cases above. The asm build keeps such an integer as its digits (no arithmetic there) and writes the same bytes as the C build.

### Planner

| Query shape | What runs |
|-------------|-----------|
| `WHERE pk = const`, `rowid = const`, `_key = const`, `_phi = const` | one index probe |
| `JOIN u ON u.pk = <earlier table's expr>` | one index probe per row |
| `JOIN u ON u._phi = t._parent` | one index probe per row (lattice parent) |
| any other `a = b` join | hash join (build once, probe per row) |
| anything else | scan of that table's row list / nested loop |

### The fast lane (hybrid)

The raw store is fast; what costs time in a SQL engine is the work around it. HDGL-SQL keeps SQL as the front door and moves each query onto the raw path wherever it can:

- **Prepared statements** (`hdgl_prepare` / `hdgl_bind_*` / `hdgl_run`): SQL text is parsed once.
- **Key lane:** a prepared `SELECT` whose `WHERE` pins a key keeps its resolved plan between runs; each run is bind → build key → one phi-index probe → emit. Plans rebuild automatically after `CREATE`/`DROP TABLE`.
- **Decoded rows:** the first time a row is read, its JSON is decoded once into an array in schema column order and kept on the record; a resolved column is then one array index. The store drops it when the row changes.
- **Scan filters:** `WHERE` terms of the form `column <op> constant` (or `?`) on the scanned table are checked straight against the decoded row before any other row work; only the rest of the `WHERE` goes through the expression evaluator.
- **Per-table row lists:** a scan touches only its own table's records.
- **Column snapshots (scans and joins):** a full scan reads its table from a per-table snapshot: every live row's decoded columns laid out column by column, text copied in (equal texts stored once), a hash of each text cell, and an integer-key map. Filters compare text by hash first and read the text only when the hashes match; a join probe on an integer primary key goes through the key map instead of the phi index. The store keeps a version counter and a change log per table (`zchg_store_type_version`, `zchg_store_type_changes`); when a table has changed, only the logged rows are reread into the snapshot (new rows appended, deleted rows marked), and the snapshot is rebuilt only when that log has been dropped (65,536 changes), a row moved to another table, or the room for new rows ran out. Single-key reads and writes never build a snapshot.
- **Insert lane:** an `INSERT ... VALUES` whose values are all plain literals (integers, decimals, `'text'`, `NULL`, optional leading minus) is read straight off the SQL text into values, with no tokens or expression tree, then goes through the same insert code as every other `INSERT` (affinity, defaults, `NOT NULL`, duplicate checks). Anything else takes the full parser.
- **Batched writes, one sign:** each `INSERT`/`UPDATE`/`DELETE` statement is written with one `write()` per strand (`zchg_store_batch_begin/end`), and its sign is appended once at its end. Frames are not signed one by one; each strand's bytes go into the statement's strand chain as they are written.
- **Smaller costs:** records come from slabs of 1024 (rows written together sit together), the store keeps the key and row text the SQL layer built instead of copying them (`zchg_store_put_phi_own`), and numbers are formatted and parsed without `printf`/`strtod` where the result is provably the same (checked against them on millions of random values).

### Not in v0.6

Subqueries inside expressions (`(SELECT ...)` as a value, `IN (SELECT ...)`, `EXISTS`), correlated subqueries, `WITH` (CTEs), window functions, `GLOB` / `REGEXP`, `COLLATE`, views, triggers, secondary indexes, `UNIQUE`/`CHECK` constraints, composite primary keys, more than one `REFERENCES` column per table, `BLOB` values, aggregate user functions, concurrent writers (v0.6 allows one writer thread with lock-free reader threads on the store API; SQL connections are still one thread each). Statements using these fail with a plain error rather than being ignored.

`BEGIN` ... `COMMIT` is one signed unit: its sign is written once, at `COMMIT`, so after a crash either all of it shows or none of it does. `ROLLBACK` (C front end) writes the old version of every row the transaction touched back, so the transaction and its undoing are both in the history and the result is signed as one statement; the asm subset refuses `ROLLBACK`. Closing the shell with a `BEGIN` still open commits it; the `sqlite3` API rolls it back, as SQLite does.

## Spiral8: S+/S− tiering, TRACE_COMMIT, Cassini epochs (v0.6)

Three parts, all in `src/zchg_store.c` (store) and `src/hdgl_sql.c` (column snapshots). None of them changes a byte of the strand files or `signs.hdgl`.

**S+ / S− (dual-spiral memory).**

- Each record now carries `frame_off` / `frame_len` (where its latest frame is in its strand), `tier` (S+ or S−) and `echo_w` (its S+ weight).
- S− keeps the record and drops only the JSON body and the decoded column cache: the SQL layer holds record pointers, and lookups, type scans and the type filter never need the body.
- `zchg_store_get`, `get_by_addr`, `scan`, `scan_type` and `scan_ref` return records with the body in memory, as before. A body in S− comes back with one `pread` of its frame (`zchg_store_touch`). A whole table comes back with sequential 1 MiB reads of the strands (`zchg_store_prefetch_type`, which the SQL layer calls before a full scan).
- **ECHO** runs only between statements (an autocommit put ends, `batch_end` / `flush`, or the last statement in flight ends), never while one runs, so a pointer you got stays good until then. With a budget set, a clock hand walks the records: each S+ weight contracts w ← w / φ, and a row whose weight falls below 1/φ⁸ goes to S−, until S+ is back under 7/8 of the budget. A row brought back is boosted w ← 0.3 + 0.7 w (the store's own EMA).
- The weight is memory only. The authority written into each frame is untouched, so the bytes on disk are the same with or without a budget.

**TRACE_COMMIT (`snap.hdgl`).**

- Close writes it when anything changed since the open (`HDGL_SNAP=0` turns it off). It holds:
  - every record (key, type, address, frame offset, authority, time, deleted, its index slot);
  - the type lists and their versions;
  - the strand signals and the block marks;
  - named blobs from the SQL layer: each table's column snapshot.
- Its header names the last statement, that statement's sign, where its record sits in `signs.hdgl`, and every strand's length. An 8-byte mark under your secret (the phi-mix chain and seal, generation = statement number, the statement's sign mixed in) covers every other byte.
- **Open.** The snapshot is used only if all of these hold:
  - its mark matches;
  - `signs.hdgl` still holds that statement, with that sign, at that place;
  - every strand is at least as long as it was.

  Then the open checks only the statements after it, reads only their frames, and starts every row in S−. Anything else (damaged or stale snapshot, wrong secret, a cut `signs.hdgl`) means the full open, exactly as v0.5.
- **SQL.** A table's first query takes its column snapshot from the blob and finds its rows again by address. A snapshot older than the table is brought up to date from the change log, or rebuilt.

**Block marks.**

- The trade of a fast open is that bytes before the snapshot are not reread. To keep "an altered byte is refused", every 4 KiB block of every strand has an 8-byte mark: the phi-mix chain under your secret, with the lane set from the strand and block number.
- Marks are made as bytes are written, and at a full open from the bytes just checked. They are kept in `snap.hdgl`.
- After a fast open, each block is checked the first time any of its bytes are read back. That covers a fault-in, a prefetch and a `HISTORY` read.
- A block that does not match makes the read fail and the store refuse writes, as at a full open.
- The last, unfinished block of each strand is read and checked at open.
- **Difference from v0.5:** an altered byte in a block nobody reads is found only by the full open (`HDGL_VERIFY_ALL=1`), not at every open.

**Cassini parity epochs (one writer, many readers).**

- `zchg_store_share(store)` turns them on. The epoch is a Fibonacci pair (A, B) → (B, A + B); Cassini's identity N = B² − AB − A² = ±1 holds mod 2⁶⁴ and changes sign at each step, and the sign is the parity.
- **Readers** (`zchg_store_get_copy`, or `zchg_store_read_enter` / `_exit` around your own reads) take no lock: they count themselves into the current parity, copy the body out, and retry if a change overlapped the read.
- **The writer** retires what it replaces (bodies, column caches, old index arrays after a rehash) instead of freeing it. At the end of each statement it steps the pair (N changes sign), waits for the readers of the old parity to leave, and frees what was retired.
- One writer thread (puts, deletes, batches, flush, close). A reader that finds a body in S− brings it back under a short lock shared with the writer's record changes.
- `make test-tier` runs 4 reader threads against a writer that rewrites, inserts (rehashes), deletes and evicts; `make test-tier-tsan` runs the same under ThreadSanitizer. Both pass.

**Measured** (`make bench-tier`, 1 M rows of 4 columns, Xeon VM, one run):

| | full open (v0.5 way) | from `snap.hdgl` |
|--|--|--|
| open | 0.55 s | 0.25–0.3 s |
| open + first `SELECT SUM(v) WHERE g = 3` | 1.5 s | 0.8–0.9 s |
| close that writes the checkpoint | — | 1.2–1.4 s (139 MB `snap.hdgl` for 111 MB of strands) |

Random `get` of 1 M keys: 1.9–2.1 M/s with every body in S+; 0.38 M/s with a budget of 1/16 of the data (each miss is one `pread`). `make bench-sql` with snapshots on measured level with v0.5, within this VM's ±10 % run-to-run spread (insert 0.93–1.09 M rows/s vs 1.11 M; prepared key read 1.5–1.9 M/s vs 1.7 M).

**Plainly.**

- A close that writes the checkpoint costs time proportional to the database: it pays off when a database is opened more often than it is written.
- `snap.hdgl` is about as big as the strands.
- Rolling back whole statements is still not detected (see below). A snapshot from before such a rollback is refused, because its statement is no longer in `signs.hdgl`.

## One sign per statement

Every statement is signed on its own, over exactly the bytes it wrote, and the signs are chained. It replaces the earlier one seal for the whole database.

- **The mix** (`include/hdgl_phimix.h`). A pair `(a, b)` stands for `a·φ + b` in ℤ[φ], every word wrapping mod 2⁶⁴. φ is carried, never computed: the rule φ² = φ + 1 gives the step `SCALE_PHI (a, b) → (a + b, a)`, add only ([Symbolic-Machine](https://github.com/stealthmachines/Symbolic-Machine)). The ladder alone is linear, so an edit of +d, −d, −d to three words in a row would leave the pair unchanged: a forgery without the key. The nonlinear turn is `FOLD`: `b ^= ROTL(a, 21); a += ROTL(b, 13) + k; b ^= ROTL(a, 34); a += b` (add and xor do not commute; the rotations are Fibonacci numbers and bring high bits back down). No multiply, no prime, no tower, no literal constants: the key pair `(k0, k1)` starts at the unit `(1, 0)`, takes 64 `SCALE_PHI` steps, then the secret in 8-byte words, then 8 finishing rounds.
- **Per statement.**
  - *strand chain:* for each strand the statement wrote, a pair started from `(k0 ^ strand, k1 + strand)` (4 rounds) takes the 8 bytes of where its bytes start, then the bytes as they are written, one step per 4-byte word (`a ^= w; SCALE_PHI; FOLD(a, b, k1)`), and is finalized with their length into a 128-bit `(d0, d1)`. Never stored.
  - *seal:* two coupled pairs started from `(k0 ^ statement number, k1)` take the previous statement's sign and the strand count (4 rounds), then each strand's `(d0, d1, length, index)` (4 rounds each, each round one `SCALE_PHI` per pair and two `FOLD`s that cross the pairs), then the Even-Mansour key sandwich (xor keys, 8 rounds, xor keys). `s0`, `s1` and the low half of `s2`, 20 bytes, are the sign.
  The key pair is made once per store.
- **`signs.hdgl`.** A 16-byte header (`HDGLSIGN`, version 3, strand count), then one record per statement: number, how many strands, each strand's (number, start, length), the 20-byte sign, and an 8-byte check of the record's own bytes (the same mix under the empty secret). The file is only appended to.
- **On open.** Every record is checked in order: numbers must run 1, 2, 3…; each strand's bytes must start exactly where the last signed statement left that strand; the sign must match (compared in constant time). Then each strand is cut to its signed length: bytes past it are an unfinished statement. If anything does not match (a wrong secret, one altered byte in a strand or in the log, records reordered, dropped or repeated, the log deleted), **nothing loads and writes are refused**; nothing is cut.
- **Crashes.** A crash before a statement's record is written loses that statement. A record torn by a crash (only the last one, told apart by its own check) is cut off with its statement. A crash in the very first statement of a new store leaves new frames and an empty log: they are cut off.
- **Older stores.** A store whose frames carry their own signature (a v0.2 or v0.3-branch store carried over with `hdgl_resign`) is checked frame by frame once, then signed as statement 1. A v0.3-branch store opened directly (one seal, `seal.hdgl`) is refused: run `hdgl_resign` on it first. Stores from in-between test builds (version-1/2 signs) are refused. Without a secret there are no signs and no check (the shell says so).

### Speed and statistics

`make bench-sign` measures the store's own sign code (`zchg_sign_with`). One core (`taskset -c 2`), Xeon @ 2.1 GHz VM, key pair made once per store:

| One statement of | multiply-free (now) | | with the norm's multiply | the 2⁶¹ − 1 tower |
|------|------|------|------|------|
| 64 B | 7.6 M/s | 484 MB/s | 7.9 M/s | 1.0–1.3 M/s |
| 256 B | 3.8 M/s | 966 MB/s | 3.8 M/s | 0.7–0.9 M/s |
| 4 KiB | 338 k/s | 1.38 GB/s | 338 k/s | 360–500 MB/s |
| 1 MiB | 1.3 k/s | 1.36 GB/s | 1.36 k/s | 360–500 MB/s |

On this Xeon a 64-bit multiply takes 3 cycles, so dropping it is level (within 4 %). The gain is on cores where multiply is slow or missing; that was not measured here.

Statistics: one input bit flipped changes 0.5001 of the 160 output bits on average; one key bit flipped, 0.4996; the worst of the 160 output bits over 100,000 messages is 0.0043 from one half, at the noise level of the sample. `make test-seal` also tries 200,000 keyless +d, −d, −d word edits: every one changes the sign.

In the store, signing costs 11–25 % of the statements per second (noisy run to run) when each statement is 10 small inserts and no `fsync` (the tower sign cost about 40 %); most of that is the extra `pwrite` of the record. Against SQLite the SQL numbers below are with signs on.

**Plainly, on security.**

- The sign is a keyed checksum from the ladder and add-rotate-xor. It has had no outside cryptanalysis; the tests here (every single-bit flip of a store refused, reorder/drop/duplicate refused, wrong secret refused, bit statistics as above) show it behaves, they do not prove it is strong.
- All nonlinearity comes from `FOLD` (carries against xor). Additions carry only upward; the rotations are what carry high bits back down. That is the first place an attacker would look. The [conscious](https://github.com/stealthmachines/conscious) threat model's point applies here: a step that is affine can be solved as a linear system from chosen inputs, which is exactly the +d, −d, −d forgery the ladder alone allows.
- Each strand chain holds 128 bits of state; the sign is 160 bits.
- Cutting whole statements off the end of the log and the strands (a rollback to an earlier state) is not detected; any chained signature kept inside the store has the same limit. Only something kept outside the store (the last statement number or sign) catches that.
- Anyone with the secret can write valid signs.

### Moving an older store to v0.4

- **v0.2 stores** were signed with a third-party hash that v0.4 does not contain, so v0.4 cannot check those signatures.
- **v0.3-branch stores** (one seal, `seal.hdgl`) were sealed with the Mersenne-prime mix that v0.4 no longer contains, so v0.4 cannot check that seal.

Opened directly, both are refused (nothing loads). `hdgl_resign` copies either kind and signs every frame again with the phi-mix; the first open with that secret, through the C build (library, shell or `libsqlite3.so.0`), checks those frames once and signs them as statement 1. After that the asm build reads it too:

```bash
make resign
./hdgl_resign ./old_store ./new_store my-secret
```

It **trusts** the old frames as they are (it cannot verify them), so run it only on a store you know is yours and intact. The old directory is never written to. v0.3 frames keep their stored keys, so `UPDATE` and `DELETE` work on them; v0.2 frames have no stored key (SELECT works; re-put a row with `zchg_store_put()` to change it through SQL). A statement that had not finished when a v0.3 store was last closed (bytes past its last seal) is carried over too: the tool cannot tell it apart without the old seal.

## Building

Requires: GCC or Clang. Nothing else for the library, shell, tests or re-sign tool. NASM for the asm builds. `libsqlite3-dev` is needed only for the SQLite comparison benchmarks and the SQLite import/export tools.

```bash
make               # libhdglsql.a
make shared        # libhdglsql.so
make shell         # ./hdglsql
make test          # store smoke test
make test-sql      # SQL layer tests (458 checks)
make sqlite3       # sqlite3/libsqlite3.so.0 + libhdgl_sqlite3.a: the sqlite3 C API on HDGL-SQL
make test-sqlite3-py # Python's sqlite3 module on SQLite and on HDGL-SQL: same output
make test-sqlite3-c  # a sqlite3 C API program on SQLite and on HDGL-SQL: same output
make test-seal     # signs: every bit flipped, reorder/drop/duplicate, wrong secret, crashes, keyless edits (44 checks)
make test-tier     # v0.6: S+/S- and ECHO, snap.hdgl fast open, block marks, damaged/stale snapshots, epochs with 4 reader threads (51 checks)
make test-tier-tsan  # the same built with ThreadSanitizer
make bench-tier    # v0.6: open + first query with and without snap.hdgl, random reads with a budget
make bench-sign    # one sign per statement: speed, bit statistics, cost in the store
make asm           # obj/hdgl_store_asm.o, the hand-written store + SQL subset (needs nasm)
make test-asm      # asm store vs C store: byte-identical files, cross-open, tamper, crash
make test-asm-sql  # asm SQL subset vs the C front end: same answers, same rows, same bytes
make test-asm-prep # asm prepared statements (prepare/bind/step/column) vs C prepared, + speed
make bench-asm     # raw store speed, asm vs C
make metal-extract # ./hdgl_metal_extract: copy the store off an hdgl_router64 disk image
make resign        # ./hdgl_resign
make bench         # raw store API throughput
make bench-sql     # the same SQL through HDGL-SQL and SQLite (needs libsqlite3-dev)
make bench-sqlite  # SQLite C API benchmark
make migrate       # hdgl_from_sqlite  (needs libsqlite3-dev)
make migrate-back  # hdgl_to_sqlite    (needs libsqlite3-dev)
make amalgamation # dist/amalgamation/sqlite3.c + sqlite3.h: everything as one C file
make elf           # dist/linux-x86_64: static hdglsql + hdgl_resign, libsqlite3.so.0, libhdglsql.a, sqlite3.h
make elf-arm64     # dist/linux-arm64: the same for 64-bit ARM (needs aarch64-linux-gnu-gcc)
make windows       # dist/windows-x86_64: hdglsql.exe, hdgl_resign.exe, sqlite3.dll (+ .def, import lib) (needs mingw-w64)
make wasm          # dist/wasm: hdgl-sqlite3.wasm + its loader, and hdgl-sqlite3.single.js (wasm inside) (needs emcc)
make sqljs SQLJS=<sql.js checkout>   # dist/sqljs: sql.js on HDGL-SQL (needs emcc)
make dist          # amalgamation + elf + windows
sh tests/bindings/run.sh   # every binding on SQLite and on HDGL-SQL: same output (see Universality)
make clean
```

## Performance (v0.4 SQL vs SQLite SQL)

`make bench-sql`: the same SQL through HDGL-SQL and the SQLite C API, both as SQL text per call (`hdgl_exec` / `sqlite3_exec`) and as prepared statements on both sides (`hdgl_prepare` / `sqlite3_prepare_v2`). 100 k users + 300 k posts. SQLite 3.45.1 in WAL mode, `synchronous=NORMAL`, 64 MB cache; HDGL-SQL writes each statement's frames and its sign before returning. **Pinned to one core** (`taskset -c 0 ./bench_sql`), on a shared 4-vCPU Xeon VM (single runs move ±20 % there). Scan and join are prepared on both sides.

| Workload | SQLite 3.45.1 | HDGL-SQL v0.4 (signs on) | |
|----------|---------------|---------------|--|
| `INSERT`, 100 rows per statement (SQL text) | 705 k rows/s | 988 k rows/s | **HDGL 1.4×** |
| `SELECT name, age FROM users WHERE id = ?`, prepared | 691 k q/s | 1.47 M q/s | **HDGL 2.1×** |
| same, SQL text each call | 281 k q/s | 517 k q/s | **HDGL 1.8×** |
| `UPDATE users SET age = age + 1 WHERE id = ?`, prepared | 71 k q/s | 270 k q/s | **HDGL 3.8×** |
| `COUNT/AVG ... WHERE age > ? AND city = ?` over 100 k rows | 5.6 ms | 1.5 ms | **HDGL 3.7×** |
| 300 k-row join on primary key + `GROUP BY` | 214 ms | 62 ms | **HDGL 3.5×** |
| one `UPDATE` by key, then the scan above, repeated | 4.9 ms per pair | 1.6 ms per pair | **HDGL 3.1×** |

(Median of 3 runs, `taskset -c 2`, Xeon @ 2.1 GHz VM, with the ℤ[φ] sign per statement and exact integers. The HDGL side measured level with the build before exact integers in an A/B on the same VM; the ratios move with the SQLite side's run-to-run spread.)

Plainly: key reads and writes are one hash probe plus an appended frame, and one sign per statement. Scans and joins read column snapshots kept current from the store's change log. Inserts skip the parser for plain literals. What this does not show: the first scan of a table after opening (or after a very large batch of changes) builds its snapshot, which costs about one ordinary row-by-row scan; and snapshots take memory (about 32 bytes per column per row, plus the text).

## Hand-written asm (hosted and bare metal)

`asm/hdgl_store.asm` (store core, one sign per statement) and `asm/hdgl_sql.asm` (SQL subset, `%include`d by it) are hand-written x86-64 NASM. One source, two builds:

- **Hosted** (`make asm`, `nasm -f elf64`): Linux syscalls only, no libc. Exports `hz_open`, `hz_put`, `hz_get`, `hz_del`, `hz_begin`/`hz_end`, `hz_each`, `hz_close`, `hz_sql(h, text)` (rows to stdout, `a|b|c` per line) and the prepared-statement calls below.
- **Metal** (`nasm -f bin -D HZ_METAL`): a module for [hdgl_router64](https://github.com/stealthmachines/hdgl_router64) v0.4. `asm/metal/hdgl_router64-v0.4-sql.patch` adds the router side: an ATA PIO `.disk_write` (Seam 1) and `.disk_flush`, a 256-byte shell line, and a `sql` command that reads the module from disk sectors 2048+ into 0xF00000 on first use and jumps to it. The build step puts `hdgl_store.bin` at sector 2048 and makes the image 40 MiB.

What the two builds do, checked rather than assumed:

- **Same bytes as C.** `make test-asm` runs random puts, deletes and statements through both stores with one clock and compares every file byte for byte, `signs.hdgl` included (78,091 checks over 9 seeds, 8 and 16 strands, plus secrets of every length from 1 to 41 bytes), then opens each database with the other build, flips a byte, uses a wrong secret, cuts a strand mid-statement, removes the sign log, crashes the first statement of a new store, and flips every bit of a small store one at a time (8,168 flips): C and asm give the same answer on every one and leave the same files. `make test-asm-sql` runs random SQL scripts (four tables, `INSERT OR REPLACE/IGNORE`, column lists, defaults, `NOT NULL`, `REFERENCES`, `UPDATE`, `DELETE`, `DROP`/`CREATE`, `BEGIN`/`COMMIT`) through `hdgl_exec` and `hz_sql`: each statement must succeed or fail in both, `SELECT`s must return the same rows, and the files must be identical after every statement (200 seeds × 800 statements: 266,970 checks, 0 failed).
- **On the router (QEMU).** `sql open <secret>`, then plain SQL after `sql`: `sql CREATE TABLE ...`, `sql INSERT ...`, `sql SELECT * FROM users`. The database survives a reboot; a wrong secret or one flipped bit in a strand sector loads nothing and refuses reads and writes. `./hdgl_metal_extract bin/hdgl_router64.img ./from_metal` copies the store off the image, and `./hdglsql -key <secret> ./from_metal` opens it with every sign matching and the same rows. On the disk the sign log lives after the 8 strands (LBA 69,640, 4 MiB) and its length in the sector at LBA 4,096, written after each record; the image stays 40 MiB. A disk from an earlier module (one seal, or version-1 signs) is refused.
- **Column caching (native, in asm).** Each table the asm SQL touches gets a column snapshot: every live row's key (as a number when it is one) and each column's JSON value with a 32-bit hash, laid out column by column. The store keeps a change log (the last 65,536 records written or deleted, from the first snapshot on); a snapshot catches up by rereading only the logged rows, and is rebuilt only when the log has wrapped past it, more than half its rows are dead, or a record changed tables. A `WHERE col = value` scan compares hashes in one tight loop and reads the bytes only on a hash match; `SELECT` output reads the cells; the next rowid is the snapshot's largest number key. Each table's parsed `CREATE TABLE` is cached too, checked against its schema record on every statement. Single-key reads and writes never touch a snapshot.
- **Speed.** Raw store (`make bench-asm`): puts C 1.7–1.9 M/s, asm 2.1–2.3 M/s, each its own signed statement; gets 5–6.3 M/s both; open + checking every sign 190–250 ms on 2 M records. SQL, one core (`taskset -c 0`), 20 k rows, statements as text through `hz_sql` and `hdgl_exec`, median of 5:

  | Workload | C front end | asm | |
  |----------|-------------|-----|--|
  | `INSERT` one row per statement, in `BEGIN`/`COMMIT` | 0.95 M/s | 0.90 M/s | level |
  | `SELECT * FROM u WHERE id = n` | 0.50 M q/s | 0.90 M q/s | asm 1.8× |
  | `UPDATE u SET age = .. WHERE id = n` | 0.22 M q/s | 0.39 M q/s | asm 1.7× |
  | `SELECT COUNT(*) FROM u WHERE age = 42` | 0.07 ms | 0.018 ms | asm ~4× |
  | `SELECT name FROM u WHERE age = 42` (222 rows out) | 2.4 ms | 0.27 ms | asm ~9× |
  | one `UPDATE` by key, then that `COUNT` | 0.42 ms | 0.02 ms | asm ~20× |

  Plainly: the asm side writes rows as `a|b` text to a buffer, the C side hands each row to a callback, so the row-output line mostly measures that. asm `SELECT` sorts its rows by key and has no `ORDER BY`, joins or aggregates beyond `COUNT(*)`.
- **Prepared statements (asm), the sqlite3 shape.** `hz_prepare(h, sql)` → `hz_bind_int` / `hz_bind_text` / `hz_bind_null` (1-based, like `sqlite3_bind_*`) → `hz_step` (100 a row, 101 done, 1 error, like `SQLITE_ROW`/`SQLITE_DONE`) → `hz_column_count` / `_name` / `_type` (1 integer, 2 real, 3 text, 5 NULL) / `_int` / `_text` → `hz_reset` / `hz_finalize`, and `hz_errmsg(h)`. Any statement of the subset takes `?`. A `SELECT ... WHERE pk = ?` keeps its plan: each step is bind → key → one probe, and the schema is rechecked only when something was written or the schema cache reused an entry. A row's columns are found in one pass over its JSON and unescaped once; their text stays valid until the next step. `make test-asm-prep` runs random scripts with values both written and bound, statements kept and reused, through `hz_*` and the C `hdgl_prepare`/`hdgl_run`: same success or failure, same rows, files identical every 50 statements and at the end (40 seeds × 1,500: 219,846 checks, 0 failed), plus fixed cases (quotes, backslashes, tabs, UTF-8, NULLs, 40 tables pushing the lane's schema out of the cache, `DROP` then `CREATE` under a kept statement, errors). Prepared, one core, 20 k rows, median of 5:

  | Workload (prepared) | C `hdgl_prepare` | asm `hz_prepare` | |
  |----------|-------------|-----|--|
  | `SELECT name, age FROM users WHERE id = ?` | 3.9 M q/s | 4.3 M q/s | level (runs move ±10 %) |
  | `UPDATE users SET age = ? WHERE id = ?` | 0.27 M/s | 0.37 M/s | asm 1.4× |
  | `INSERT INTO users VALUES (?, ?, ?)` | 1.19 M/s | 0.94 M/s | C 1.3× |

  Plainly: an asm prepared `INSERT` still parses its text on every step (C has an insert lane), so it is the one row where C leads.

The asm SQL subset, plainly:

- `CREATE TABLE [IF NOT EXISTS] t (col TYPE [PRIMARY KEY] [NOT NULL] [DEFAULT literal] [REFERENCES u[(c)]], ..., [PRIMARY KEY (col)])`, `DROP TABLE [IF EXISTS]`
- `INSERT [OR REPLACE | OR IGNORE] INTO t [(cols)] VALUES (...), ...` (up to 512 rows a statement), rowids as in C
- `SELECT * | COUNT(*) | col, ... FROM t [WHERE col = value]`, rows in key order
- `UPDATE t SET col = value, ... [WHERE col = value]` (not the primary key), `DELETE FROM t [WHERE col = value]`
- `BEGIN` / `COMMIT` (one sign), `;`-separated statements, integers, `'text'`, `NULL`
- Integers past 64 bits (up to |v| < 2⁴⁰⁹⁵, as in C) are kept as their digits, leading zeros off, and written as them: the same row bytes as the C build, no wrap. An `INTEGER` column takes `'-0001234...'` text as that number; `WHERE` on an `INTEGER` column gives a bound text the same affinity. `hz_column_type` reports such a value as text (3), as the C API does.
- Not in asm: real numbers, expressions, `ORDER BY`/`GROUP BY`/joins, other operators, `HISTORY`, tables read without `CREATE TABLE`. Those stay in the C build, which reads every database the asm build writes. Table names are matched as written (the C build ignores case).
- The metal build keeps 8 strands of 4 MiB each and has no free(): memory comes from one arena until `sql close`.

## SQLite Compatibility (the sqlite3 C API)

`make sqlite3` builds `sqlite3/libsqlite3.so.0`: the sqlite3 C API (the same function names, constants and `sqlite3.h`, our own header) running on HDGL-SQL, plus `libhdgl_sqlite3.a` for static linking. A program or language binding that loads the system `libsqlite3.so.0` runs on HDGL-SQL when pointed at it:

```bash
make sqlite3
LD_LIBRARY_PATH=$PWD/sqlite3 python3 my_app.py          # Python's own sqlite3 module
cc my_app.c -Isqlite3 sqlite3/libhdgl_sqlite3.a -lm -pthread   # a C program, statically
```

Checked, not assumed:

- `make test-sqlite3-py`: Python's built-in `sqlite3` module (3.11, 3.12, 3.13 tried) runs one script on real SQLite and on HDGL-SQL, and the 41 lines of output are identical: `lastrowid`, `rowcount`, named and `?` parameters, `executemany`, `description`, types and `NULL`, joins, `GROUP BY`, `ROLLBACK`, the `with` block, `IntegrityError` on a duplicate key, `executescript` with comments, `Row` factory, Unicode, reopen, `:memory:`.
- `make test-sqlite3-c`: one C program built against SQLite and against HDGL-SQL prints what every call returns (open, exec with callback, prepare with tail, named parameters, bind/step/column/reset/finalize, changes, last rowid, errors and extended error codes, busy close, reopen): 43 lines, identical.

Differences, plainly:

- The filename is a **directory** (the strand files and `signs.hdgl`); `:memory:` is a temporary directory removed at close. The secret comes from the URI (`file:db?key=...`), else `$HDGL_KEY`, else a fixed default (then anyone can write valid signs: set a key).
- It does not read or write SQLite files (`hdgl_from_sqlite` / `hdgl_to_sqlite` convert).
- The SQL is HDGL-SQL's dialect (above), not all of SQLite's. Through the sqlite3 API a name that is no table and has no rows is `no such table` at prepare, as in SQLite (the native `hdgl_*` API still reads it as an empty record type). BLOBs (`SQLITE_MISMATCH`: rows are JSON text), aggregate and window user functions, collations, virtual tables, the backup API (copy the directory instead), extensions and authorizer callbacks return an error with a plain message instead of working. Uncommitted work is rolled back at close.
- Integers past 64 bits stay exact (see above) and come back as `TEXT` digits; SQLite would have turned them into a `REAL`.
- It reports itself as SQLite 3.46.1 (`sqlite3_libversion`), because bindings check the version; `sqlite3_sourceid()` says `HDGL-SQL v0.6 sqlite3 C API`.

## Universality: bindings, exe, elf, wasm

Two ways in, and every SQLite binding uses one of them:

1. **Load the library.** A binding that links the system SQLite (`libsqlite3.so.0`, `sqlite3.dll`) runs on HDGL-SQL when HDGL-SQL's library comes first: `LD_LIBRARY_PATH=dist/linux-x86_64` on Linux, `sqlite3.dll` next to the program (or first on `PATH`) on Windows. Nothing in the binding changes.
2. **Compile the one file.** A binding that compiles SQLite's `sqlite3.c` into itself compiles `dist/amalgamation/sqlite3.c` (from `make amalgamation`) instead; it has the same functions, constants and `sqlite3.h` structures.

Checked here, each against real SQLite with the same script (`tests/bindings/`, `sh tests/bindings/run.sh`; the HDGL-SQL run must also leave a signed store directory behind, which proves the binding really loaded HDGL-SQL):

| Language | Binding (version tried) | Way in | Result |
|----------|------------------------|--------|--------|
| Python | `sqlite3` module (3.13) | library | same 41 lines |
| C | sqlite3 C API | library or one file | same 43 lines (`make test-sqlite3-c`) |
| C++ | SQLiteCpp | library | same 13 lines |
| PHP | `SQLite3` + `PDO_SQLITE` (PHP 8.3) | library | same 16 lines, incl. a user function and `PRAGMA table_info` |
| Ruby | `sqlite3` gem 2.10 (`--enable-system-libraries`) | library | same 14 lines, incl. a transaction block and a Ruby user function |
| Go | `mattn/go-sqlite3` 1.14 (`-tags libsqlite3`) | library | same 10 lines, incl. a Go user function |
| Rust | `rusqlite` 0.32 | library (or `bundled` with the one file) | same 9 lines, incl. a Rust user function |
| C# / .NET | `Microsoft.Data.Sqlite` 8.0 + `SQLitePCLRaw.provider.sqlite3` | library | same 9 lines (only the version line differs: it shows HDGL-SQL's) |
| Java / Kotlin | `sqlite-jdbc` 3.47 (its JNI glue linked to the system library) | library | same 15 lines, incl. `getTables` / `getColumns` / `getPrimaryKeys` / `getImportedKeys` |
| JavaScript (Node) | `better-sqlite3` 11 (`node-gyp rebuild --sqlite3=dist/amalgamation`) | one file | same 14 lines, incl. a JavaScript user function |
| JavaScript (browser / Node) | `sql.js` 1.8 (`make sqljs`) | one file, WebAssembly | same 14 lines, incl. `export()` and reopening the bytes |
| WebAssembly | `hdgl-sqlite3.wasm` (`make wasm`), the C API through `cwrap` | one file | store written and read back in the module's file system |

Platforms:

- **Linux x86-64 ELF** (`make elf`): `hdglsql` and `hdgl_resign` are static (they run on any x86-64 Linux, no libraries needed), plus `libsqlite3.so.0` (with a `libsqlite3.so` link), `libhdglsql.a` and `sqlite3.h`. Built for plain x86-64 (no newer instructions).
- **Linux arm64 ELF** (`make elf-arm64`): the same set; run under `qemu-aarch64` here, it opened a store written on x86-64 and computed exact integers.
- **Windows x86-64** (`make windows`, mingw-w64): `hdglsql.exe`, `hdgl_resign.exe`, `sqlite3.dll` exporting the same 287 functions plus the three Windows-only ones (`sqlite3_win32_*`), `sqlite3.def` and `libsqlite3.dll.a`. They need only `KERNEL32.dll` and `msvcrt.dll`. Built and inspected here, but not run (no working Windows emulator in the build machine): try `hdglsql.exe`, or put `sqlite3.dll` in Python's `DLLs` folder.
- **WebAssembly** (`make wasm`): `hdgl-sqlite3.js` + `hdgl-sqlite3.wasm`, and `hdgl-sqlite3.single.js` with the wasm inside (simplest in Node: `require('./hdgl-sqlite3.single.js')().then(M => ...)`). The database lives in the module's file system (in memory unless you mount one).
- **sql.js** (`make sqljs SQLJS=<sql.js checkout>`): builds sql.js's own JavaScript API on HDGL-SQL. sql.js treats a database as one file in three places (open from bytes, `export()`, `close()`); `tools/sqljs/build.sh` swaps those three lines for `tools/sqljs/hdgl-pack.js`, which packs the store directory into one byte array (`HDGLSQL1` + the files) and back. An SQLite file image can't be opened this way.

Not ports of this code, and what to do instead:

- **Pure rewrites of SQLite** (`modernc.org/sqlite` in Go, Limbo / Turso in Rust, the official SQLite WASM build) carry their own SQLite engine, rewritten in their language; none of them can load another library. In Go, use `mattn/go-sqlite3` with `-tags libsqlite3` (above). In Rust, use `rusqlite`. In the browser, use `sql.js` on HDGL-SQL or `hdgl-sqlite3.wasm`.
- **`bun:sqlite`** can load another library only on macOS (`Database.setCustomSQLite`); elsewhere it uses the SQLite built into Bun. Not tried here.
- **`System.Data.SQLite`** (the older .NET provider) ships its own `SQLite.Interop.dll` with SQLite compiled in; use `Microsoft.Data.Sqlite` with `SQLitePCLRaw.provider.sqlite3` instead, which loads the system library.

Underneath, records are still addressed by phi-tau geometric hash, stored in append-only strand logs, and reachable by key, type, or lattice ancestry through the raw API.

## What This Repository Is

This repository is the canonical HDGL-SQL storage engine — a self-contained library that builds to `libhdglsql.a` (static) or `libhdglsql.so` (shared) using the included Makefile.

Source files:

- `include/hdgl_sql.h`, `src/hdgl_sql.c` — the SQL front end (tokenizer, parser, planner, executor)
- `include/zchg_core.h` — frame protocol, frame header struct, signing declarations
- `include/zchg_lattice.h` — phi-spiral routing and EMA API declarations
- `include/zchg_store.h` — full store API, record types, strand signal types
- `include/hdgl_phimix.h`, `src/hdgl_phimix.c` — the keyed ℤ[φ] mix (`SCALE_PHI` + `FOLD`, mod 2⁶⁴, no multiply): signs statements, and frames for `hdgl_resign`
- `src/zchg_frame.c` — frame serialization, sign/verify
- `src/zchg_lattice.c` — phi-tau hash, strand routing, EMA, provisioner pipeline
- `src/zchg_store.c` — strand files, append-only write path, boot-scan, in-memory lattice index, per-table row lists
- `tools/hdglsql.c` — the shell; `tools/hdgl_resign.c` — v0.2 / v0.3-branch → v0.4 re-sign; `tools/hdgl_metal_extract.c` — store off a router disk image
- `asm/hdgl_store.asm`, `asm/hdgl_sql.asm` — the hand-written x86-64 store and SQL subset (hosted and metal); `asm/metal/` — the hdgl_router64 patch
- `tests/test_sql.c` — SQL layer tests; `tests/test_seal.c` — signs; `tests/test_asm.c`, `tests/test_asm_sql.c` — asm against C

This repository intentionally does not include the daemon, HTTP front door, or application runtime.

## Mental Model

HDGL-SQL persists records as append-only frame history.

- **Key → phi_addr:** A logical key (e.g. `"session:abc123"`) is hashed with `zchg_compute_phi_tau` to a 64-bit phi address.
- **phi_addr → strand:** `phi_addr & (strand_count - 1)` maps the address to one of N strand files (N is a power-of-2, default 8).
- **Write path:** PUT appends a new signed frame to that strand file. History is preserved — no in-place overwrite.
- **Read path:** GET resolves the key to phi_addr and returns the latest in-memory reduced record.
- **Boot recovery:** On startup, each strand file is scanned sequentially and reduced into an in-memory index.

## On-Disk Layout

Each strand is one append-only file. Strands 0–7 use geometric names; strands 8+ use `strand_N.hdgl`:

```
strand_0_point.hdgl
strand_1_line.hdgl
strand_2_triangle.hdgl
strand_3_tetrahedron.hdgl
strand_4_pentachoron.hdgl
strand_5_hexacross.hdgl
strand_6_heptacube.hdgl
strand_7_octacube.hdgl
strand_8.hdgl          (v0.2, if strand_count > 8)
strand_9.hdgl
...
strand_N.hdgl
signs.hdgl             (v0.4: one 20-byte sign per statement, append only)
snap.hdgl              (v0.6: TRACE_COMMIT checkpoint, rewritten at close; optional, older versions ignore it)
```

Every frame is serialized as:

- `[zchg_frame_header_t]`
- `[payload bytes]`

Frame payload encoding used by the store:

- `[uint8 type_len | flags]` `[type bytes]`
- `[uint8 ref_len]` `[ref bytes]`
- v0.3, flag `0x80`: `[uint16 key_len LE]` `[key bytes]` — the logical key
- `[json payload bytes]`

v0.3 flags sit in the top bits of the first byte (type names are at most 31 bytes, so those bits were always zero): `0x80` = key follows, `0x40` = tombstone. v0.2 frames decode exactly as before.

`ref` is normally a 16-char hex parent phi address for lattice ancestry.

## Authority Signal

Each record and strand carries analog authority `authority_w` in range [0, 1].

- On write: EMA rises toward 1.0.
- On replay/merge: latest frame contributes to reduced authority state.

The value is encoded into frame header `reserved` as 24.8 fixed-point.

## Public API

Primary API from `include/zchg_store.h`:

```
Return codes:
  ZCHG_OK (0)               success
  ZCHG_ERR (-1)             general error
  ZCHG_ERR_WRONG_SHARD (-2) key belongs to a different shard (multi-node routing)
  ZCHG_ERR_INDEX_OOM (-3)   index rehash failed (OOM at 16 M slot cap)
  ZCHG_ERR_NOT_FOUND (-4)   v0.3: delete of a key that is not live
```

Records (`zchg_store_record_t`) gain `key` (the logical key; NULL for v0.2 frames) and `deleted` in v0.3.

**Open / close:**

- `zchg_store_open(store, dir, secret, secret_len)` — open with defaults (8 strands, 4096 index hint, no sharding). v0.1-compatible wrapper around `open_ex`.
- `zchg_store_open_ex(store, dir, secret, secret_len, strand_count, index_cap_hint, shard_id, shard_count)` — full v0.2 open. `strand_count=0` defaults to 8; `index_cap_hint=0` defaults to 4096 and grows automatically; `shard_count=1` disables sharding.
- `zchg_store_close(store)` — flush pending writes, close descriptors, free all heap.
- `zchg_store_flush(store)` — force buffered frames to disk.

**Read / write:**

- `zchg_store_put(store, key, record_type, lattice_ref, payload, payload_len)` — append new record version. Returns `ZCHG_ERR_WRONG_SHARD` if key hashes to a different shard.
- `zchg_store_delete(store, key)` — v0.3: append a tombstone; the row leaves get/scan, its history stays on disk.
- `zchg_store_frames(store, phi_addr, record_type, cb, user)` — v0.3: walk every signed frame on disk (a key's or a type's full history).
- `zchg_store_type_rows(store, record_type, &rows)` — v0.3: read-only view of one type's row list (skip `rec->deleted`).
- `zchg_store_batch_begin/end(store)` — v0.3: hold frames and write each strand once at the end; held frames are signed at the end, four side by side (threads for 1024+).
- `zchg_store_put_phi(store, key, phi, type, ref, payload, len)` / `zchg_store_put_phi_own(...)` — v0.3: put when the caller already computed the key's phi address; the `_own` form takes malloc'd key and payload as the record's own copies.
- `zchg_store_type_version(store, record_type)` / `zchg_store_type_changes(store, record_type, since, &rows)` — v0.3: a per-type counter that moves on every change, and the rows behind each step (for keeping derived data such as column snapshots current).
- `zchg_compute_phi_tau_from(state, tail, len)` — v0.3 (`zchg_lattice.h`): continue a phi-tau hash from the state after a known prefix (key probes hash only the primary key digits after `"table/"`).
- `zchg_store_get(store, key)` — latest record by key.
- `zchg_store_get_by_addr(store, phi_addr)` — latest record by phi address.
- `zchg_store_scan(store, cb, user)` — iterate all live records.
- `zchg_store_scan_type(store, record_type, cb, user)` — iterate by record_type.
- `zchg_store_scan_ref(store, lattice_ref, cb, user)` — iterate children by lattice_ref.

**v0.6 (Spiral8):**

- `zchg_store_touch(store, rec)` — bring a record's body back from S− (0 ok); `zchg_store_prefetch_type(store, type)` — a whole type back with sequential reads.
- `zchg_store_set_hot_budget(store, bytes)` (or `HDGL_HOT_BUDGET=64M`), `zchg_store_echo(store)`, `zchg_store_tier_enter/leave(store)` (around a statement: nothing is evicted inside), `zchg_store_tier_stats(store, &stats)`.
- `zchg_store_find_addr(store, phi)` — a record in any tier, deleted or not, without its body; `zchg_store_scan_type_keys(...)` — a type scan that never fetches bodies.
- `zchg_store_checkpoint(store)` — write `snap.hdgl` now (close does it when anything changed); `zchg_store_snap_put(store, name, data, len)` / `zchg_store_snap_blob(store, name, &len)` — named data kept in it.
- `zchg_store_share(store)`, `zchg_store_get_copy(store, key, &json, &len)`, `zchg_store_read_enter/exit(store, parity)`, `zchg_store_epoch(store, &a, &b, &parity)` — Cassini parity epochs.
- Environment: `HDGL_HOT_BUDGET` (bytes, `k`/`M`/`G`), `HDGL_SNAP=0` (no checkpoints), `HDGL_VERIFY_ALL=1` (always the full open).

**Signals and routing:**

- `zchg_store_strand_signals(store, out[8])` — read first 8 per-strand authority + counts. For stores with `strand_count > 8` use `strand_signals_n`.
- `zchg_store_strand_signals_n(store, out, out_count)` — fill `out` with all `strand_count` entries.
- `zchg_store_shard_of(key, shard_count)` — compute which shard owns a key (pre-routing helper for multi-node deployments).
- `zchg_store_phi_addr(key)` — utility: key → phi address.

## v0.2 Scaling Features

### Arbitrary strand count

Pass `strand_count` to `zchg_store_open_ex`. Must be a power of 2, range 8–256. Strand routing uses `phi_addr & (strand_count - 1)` — any power-of-2 count spreads load evenly.

```c
zchg_store_t store;
/* 64 strands, 32 K index hint */
zchg_store_open_ex(&store, "./hdgl_store", secret, slen, 64, 32768, 0, 1);
```

### Dynamic growing index

The in-memory index starts at `index_cap_hint` (default 4096) and automatically doubles when load exceeds 75%, up to a maximum of 16 M slots (`ZCHG_STORE_INDEX_CAP_MAX = 1 << 24`). No recompile required — the index grows on demand.

`zchg_store_put` returns `ZCHG_ERR_INDEX_OOM (-3)` only if a rehash allocation fails at or above the 16 M cap.

### Shard-aware multi-node routing

A shard is identified by `(phi_addr >> 32) % shard_count`. Open each node's store with its own `shard_id`; `put()` returns `ZCHG_ERR_WRONG_SHARD (-2)` for keys that belong to a different node. Pre-route with `zchg_store_shard_of()`:

```c
uint32_t shard = zchg_store_shard_of(key, num_nodes);
send_to_node(shard, key, payload);  /* application routing */
```

Each node opens its store as:
```c
zchg_store_open_ex(&store, dir, secret, slen, 8, 0, shard_id, num_nodes);
```

## How To Integrate

**Option A — link the prebuilt library (recommended):**

```bash
make          # produces libhdglsql.a

cc -O3 -I/path/to/hdgl-sql/include your_app.c \
    -L/path/to/hdgl-sql -lhdglsql -lm -o your_app
```

**Option B — compile sources directly into your build:**

```bash
cc -O3 -Iinclude -c src/*.c        # hdgl_phimix, zchg_frame, zchg_lattice, zchg_store, hdgl_sql
cc -O3 -Iinclude your_app.c *.o -lm -o your_app
```

## Minimal Usage Example

```c
#include "zchg_store.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    zchg_store_t store;

    /* raw store API (v0.1-compatible): 8 strands, 4096 index, no sharding */
    const char *secret = "hdgl-demo-secret";
    if (zchg_store_open(&store, "./hdgl_store", secret, strlen(secret)) != 0) {
        fprintf(stderr, "store open failed\n");
        return 1;
    }

    const char *key  = "session:abc123";
    const char *json = "{\"user\":\"alice\",\"score\":42}";

    if (zchg_store_put(&store, key, "session", NULL, json, strlen(json)) != 0) {
        fprintf(stderr, "store put failed\n");
        zchg_store_close(&store);
        return 1;
    }

    zchg_store_record_t *rec = zchg_store_get(&store, key);
    if (rec) {
        printf("phi=%016llx strand=%u type=%s authority=%.3f payload=%s\n",
               (unsigned long long)rec->phi_addr,
               rec->strand_id,
               rec->record_type,
               rec->authority_w,
               rec->payload ? rec->payload : "");
    }

    zchg_store_flush(&store);
    zchg_store_close(&store);
    return 0;
}
```

## Operational Notes

- Append-only semantics preserve history naturally. Records are never overwritten in-place.
- The in-memory index starts at `ZCHG_STORE_INDEX_CAP_DEFAULT` (4096 slots) and grows automatically at 75% load, doubling up to `ZCHG_STORE_INDEX_CAP_MAX` (16 M slots). Pass a larger `index_cap_hint` to `open_ex` to pre-size for large working sets and avoid rehash overhead.
- `WBUF_FLUSH_COUNT` in `src/zchg_store.c` controls write batching. Default is 1 (every frame written immediately). Raise to N to coalesce N frames per `writev` for higher PUT throughput at the cost of up to N frames of durability window.
- Single-threaded access assumptions apply unless your host app adds external synchronization. This includes the SQL layer.
- Set `HDGL_QUIET=1` to silence the strand summary printed on open (the shell sets it).
- Boot-scan time is proportional to total frames on disk across all strand files.
- Multiple store instances in the same process are fully independent — no static globals.

## Raw store API performance (v0.2, historical)

These are the v0.2 numbers for the raw C API (no SQL parsing, no row decoding). Note the SQLite column here ran real SQL while the HDGL column called `put/get/scan` directly, so it is not like-for-like; the v0.4 SQL-vs-SQL table above is. Since v0.3 the store signs with its own phi-mix; v0.2's third-party hash is gone.

Benchmarked on an i7-6700T (4 cores / 8 threads, 2.80 GHz), WSL2. Run `make bench` to reproduce.

### v0.2 direct library throughput (`make bench`)

Zero network overhead. Single-threaded C API calls in a tight loop. 8 strands, dynamic index.

| Operation | Throughput | Notes |
|-----------|-----------|-------|
| PUT (signed append) | **116,829 req/s** | HMAC-SHA256 per frame + disk append |
| GET (phi-tau index) | **11,488,061 req/s** | O(1) in-memory Fibonacci hash index |
| SCAN (full index walk) | **28,323,146 req/s** | Iterates all live records in index |
| STRAND SIGNALS (EMA) | **22,068,819 req/s** | Reads per-strand EMA authority state |

v0.1 PUT was ~171 K req/s using fixed static arrays. The v0.2 difference (~30%) is heap indirection plus the load-factor check on every insert. GET, SCAN, and SIGNALS deltas are similar in origin.

### Through HTTP daemon (200 concurrent, 10s run)

Numbers when HDGL-SQL sits behind the full HTTP/epoll daemon (TCP + syscall overhead included).

| Operation | Throughput | Notes |
|-----------|-----------|-------|
| GET (key lookup) | ~82,000 req/s | Includes TCP round-trip, epoll dispatch |
| PUT (signed append) | ~4,000 req/s | Disk write + HMAC + HTTP overhead |
| Strand signal read | ~57,000 req/s | HTTP round-trip to EMA state |
| Error rate | 0 | 10-second run, 200 concurrent connections |

### HDGL-SQL v0.2 vs SQLite C API (WAL) — apples-to-apples

Both benchmarks: same hardware, same phase duration, direct C API, no Python, no GIL, no HTTP. SQLite 3.37.2, WAL mode, `PRAGMA synchronous=NORMAL`, 64 MB page cache. HDGL-SQL with `WBUF_FLUSH_COUNT=1`.

| Operation | SQLite 3.37.2 (C API, WAL) | HDGL-SQL v0.2 (C API) | Delta |
|-----------|---------------------------|----------------------|-------|
| PUT / INSERT | 267,009 req/s | **116,829 req/s** | SQLite 2.3x faster |
| GET / SELECT PK | 201,851 req/s | **11,488,061 req/s** | **HDGL 57x faster** |
| SCAN / SELECT * | 186,750 req/s | **28,323,146 req/s** | **HDGL 152x faster** |
| Signals / GROUP BY | 114,019 req/s | **22,068,819 req/s** | **HDGL 194x faster** |

In v0.2, PUT was the one phase where SQLite had the edge (HMAC-SHA256 per frame). Raise `WBUF_FLUSH_COUNT` in `src/zchg_store.c` to coalesce N frames per flush and push PUT throughput substantially higher at the cost of a small durability window.

GET is where the architectures diverge: SQLite must descend a B-tree to resolve a primary key. HDGL-SQL resolves a key by a single Fibonacci hash into a flat open-address array — O(1) with no tree traversal.

### Prior Python-gateway SQLite comparison (for historical context)

The original comparison was measured against the MUD session-store workload. SQLite numbers were Python `sqlite3` under GIL contention.

| Operation | SQLite WAL (Python, GIL) | HDGL-SQL (HTTP daemon) |
|-----------|--------------------------|------------------------|
| Baseline no-op read | 403,062 req/s | 83,286 req/s |
| Write (PUT / upsert) | 10,015 req/s | ~4,000 req/s |
| Read by key | **18 req/s** | **85,421 req/s** |
| Aggregate / scan | **114 req/s** | ~57,000 req/s |

SQLite's keyed read collapsed to 18 req/s under concurrent load because the Python GIL serializes every `SELECT` through a single connection. HDGL-SQL's phi-tau index has no locking on reads.

## Migration: SQLite → HDGL-SQL

`hdgl_from_sqlite` imports any SQLite table into HDGL-SQL binary strand files in a single pass. Build with `make migrate`.

```
./hdgl_from_sqlite <sqlite_path> <table> <key_col> <hdgl_store_dir> [secret] [strand_count]
```

| Argument | Description |
|----------|-------------|
| `sqlite_path` | Path to the `.db` / `.sqlite3` file |
| `table` | Table name to read |
| `key_col` | Column to use as the HDGL-SQL record key |
| `hdgl_store_dir` | Output directory for HDGL-SQL strand binary files |
| `secret` | signing secret (default: `hdgl-migrate-secret`) |
| `strand_count` | Number of strand files (default: 8; must be power of 2, max 256) |

**Lossless guarantees:**

- NULL, INTEGER, FLOAT, TEXT columns are represented exactly in JSON.
- BLOB columns are hex-encoded as `"\x<hexdata>"` strings — no null-byte truncation. `hdgl_to_sqlite` decodes these back to raw BLOB on reverse export.
- Rows larger than 65 536 bytes are explicitly skipped and counted.
- v0.2 index grows dynamically (up to ~12 M unique keys). Above that `ZCHG_ERR_INDEX_OOM` is returned and the row is counted as skipped.

**Example:**

```sh
./hdgl_from_sqlite frontierland.db hdgl_lattice phi_addr ./hdgl_store mykey 8
```

After import, query it with SQL (`./hdglsql -key mykey ./hdgl_store "SELECT * FROM row LIMIT 10"` — imported rows are a schemaless table named after their record_type) or the `zchg_store_get()` / `zchg_store_scan()` API. The source SQLite file is never written to.

## Migration: HDGL-SQL → SQLite

`hdgl_to_sqlite` exports all live records from an HDGL-SQL store into a SQLite table. Build with `make migrate-back`.

```
./hdgl_to_sqlite <hdgl_store_dir> <sqlite_path> [table] [secret] [strand_count]
```

| Argument | Description |
|----------|-------------|
| `hdgl_store_dir` | Directory with HDGL-SQL strand binary files |
| `sqlite_path` | Output SQLite database (created if absent) |
| `table` | Table name (default: `hdgl_records`) |
| `secret` | signing secret (must match the source store) |
| `strand_count` | Must match the `strand_count` the store was created with (default: 8) |

Output table schema:

```sql
CREATE TABLE hdgl_records (
    phi_addr    TEXT NOT NULL,   -- 16-char hex of the phi-tau hash
    strand_id   INTEGER NOT NULL,
    record_type TEXT,
    lattice_ref TEXT,
    authority_w REAL,
    payload     TEXT,
    PRIMARY KEY (phi_addr)
);
```

> **Note:** The original string key is not stored in `zchg_store_record_t` — phi-tau addressing is a one-way hash. `phi_addr` (as hex) is used as the SQLite primary key. If the store was populated by `hdgl_from_sqlite`, the original key value is in the `payload` JSON under the source column name.

**Roundtrip lossless** when the store was populated by `hdgl_from_sqlite`: the `payload` column carries the original row as JSON. Reconstruct original columns with SQLite JSON1:

```sql
SELECT key, json_extract(payload, '$.col_name') FROM hdgl_records;
```

BLOB columns encoded by `hdgl_from_sqlite` as `"\x..."` are stored as-is in `payload`. They can be decoded client-side or in a follow-up migration step.

**Note:** Only the latest live record per key is exported (what is in the in-memory index). Historical frame versions (older writes for the same key) remain on disk and are replayed on the next `open`.

**Example:**

```sh
./hdgl_to_sqlite ./hdgl_store out.db hdgl_records mykey 8
```

## Repository Purpose

This repo exists to publish and preserve the HDGL-SQL storage standard implementation in isolation from unrelated runtime modules.

## License

See LICENSE.
