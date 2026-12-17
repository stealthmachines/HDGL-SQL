# HDGL-SQL

HDGL-SQL is an embeddable storage engine — a compiled library (`libhdglsql.a` / `libhdglsql.so`) you link directly into your application, the same deployment model as SQLite, with a different storage architecture underneath.

It stores signed binary frames in append-only strand files, with deterministic key routing by phi-tau hash and EMA-based analog authority signaling.

**v0.3 adds:** a SQL front end and a `sqlite3`-style shell on top of the strand store, and drops OpenSSL. Tables, rows, primary keys, joins, `WHERE` / `GROUP BY` / `ORDER BY`, `UPDATE`, `DELETE`, plus things the strand store gives for free: every past version of every row (`HISTORY`), lattice-parent joins, and per-row phi address / strand / authority columns. Pure C, no third-party code in the library.

**v0.2 added:** arbitrary strand count (8–256, power-of-2), a dynamic growing index (up to 16 M slots), shard-aware multi-node routing, and per-store write buffers with no static globals.

## v0.3 in one minute

```bash
make shell
./hdglsql -key my-secret ./mydb
```

```
HDGL-SQL v0.3  store ./mydb  (8 strands, signed)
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

v0.2 already had the pieces; v0.3 gives them SQL names. Nothing below is a second storage engine — every SQL row is an ordinary strand-store record.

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

## SQL dialect (v0.3)

```
CREATE TABLE [IF NOT EXISTS] t (col [type] [PRIMARY KEY] [NOT NULL] [DEFAULT lit] [REFERENCES u], ...
                                [, PRIMARY KEY (col)] [, FOREIGN KEY (col) REFERENCES u])
DROP TABLE [IF EXISTS] t
INSERT [OR REPLACE | OR IGNORE] INTO t [(cols)] VALUES (...), (...)
SELECT [DISTINCT] cols FROM t [AS a] [HISTORY]
       [[LEFT] JOIN u [AS b] ON expr | , u] ...
       [WHERE expr] [GROUP BY expr, ...] [HAVING expr]
       [ORDER BY expr [ASC|DESC], ...] [LIMIT n [OFFSET m]]
UPDATE t SET col = expr, ... [WHERE expr]
DELETE FROM t [WHERE expr]
BEGIN / COMMIT
```

Expressions: literals, columns, `+ - * / % ||`, `= == != <> < <= > >=`, `AND OR NOT`, `IS [NOT] NULL`, `IS [NOT]`, `[NOT] LIKE`, `[NOT] IN (...)`, `[NOT] BETWEEN`. Functions: `LOWER UPPER LENGTH ABS ROUND SUBSTR COALESCE IFNULL TYPEOF MIN MAX` (scalar) and `PHI(text)` (the phi address of a key). Aggregates: `COUNT(*) COUNT SUM AVG MIN MAX TOTAL`.

Behaviour follows SQLite where it is cheap to: column type affinity (`INTEGER` columns turn `'45'` into `45`, `REAL` keeps `1.0`), three-valued NULL logic, integer division, NULL on divide by zero, auto-assigned integer primary keys, select-list aliases usable in `WHERE`/`GROUP BY`/`HAVING`/`ORDER BY`, plain scans come out in primary-key order, `GROUP BY` output sorted by the group terms. A multi-row `INSERT` checks every row before writing any.

### Planner

| Query shape | What runs |
|-------------|-----------|
| `WHERE pk = const`, `rowid = const`, `_key = const`, `_phi = const` | one index probe |
| `JOIN u ON u.pk = <earlier table's expr>` | one index probe per row |
| `JOIN u ON u._phi = t._parent` | one index probe per row (lattice parent) |
| any other `a = b` join | hash join (build once, probe per row) |
| anything else | scan of that table's row list / nested loop |

### The fast lane (hybrid)

The raw store is fast; what costs time in a SQL engine is the work around it. v0.3 keeps SQL as the front door and moves each query onto the raw path wherever it can:

- **Prepared statements** (`hdgl_prepare` / `hdgl_bind_*` / `hdgl_run`): SQL text is parsed once.
- **Key lane:** a prepared `SELECT` whose `WHERE` pins a key keeps its resolved plan between runs; each run is bind → build key → one phi-index probe → emit. Plans rebuild automatically after `CREATE`/`DROP TABLE`.
- **Decoded rows:** the first time a row is read, its JSON is decoded once into an array in schema column order and kept on the record; a resolved column is then one array index. The store drops it when the row changes.
- **Scan filters:** `WHERE` terms of the form `column <op> constant` (or `?`) on the scanned table are checked straight against the decoded row before any other row work; only the rest of the `WHERE` goes through the expression evaluator.
- **Per-table row lists:** a scan touches only its own table's records.
- **Column snapshots (scans and joins):** a full scan reads its table from a per-table snapshot: every live row's decoded columns laid out column by column, text copied in (equal texts stored once), a hash of each text cell, and an integer-key map. Filters compare text by hash first and read the text only when the hashes match; a join probe on an integer primary key goes through the key map instead of the phi index. The store keeps a version counter and a change log per table (`zchg_store_type_version`, `zchg_store_type_changes`); when a table has changed, only the logged rows are reread into the snapshot (new rows appended, deleted rows marked), and the snapshot is rebuilt only when that log has been dropped (65,536 changes), a row moved to another table, or the room for new rows ran out. Single-key reads and writes never build a snapshot.
- **Insert lane:** an `INSERT ... VALUES` whose values are all plain literals (integers, decimals, `'text'`, `NULL`, optional leading minus) is read straight off the SQL text into values, with no tokens or expression tree, then goes through the same insert code as every other `INSERT` (affinity, defaults, `NOT NULL`, duplicate checks). Anything else takes the full parser.
- **Batched writes:** each `INSERT`/`UPDATE`/`DELETE` statement is written with one `write()` per strand (`zchg_store_batch_begin/end`). Frames staged in a statement are signed at its end, four at a time side by side (independent chains the CPU can overlap), and on worker threads when a statement stages 1024 frames or more (`HDGL_SIGN_THREADS` caps the thread count, default up to 8). Signatures are identical to signing one frame at a time.
- **Smaller costs:** records come from slabs of 1024 (rows written together sit together), the store keeps the key and row text the SQL layer built instead of copying them (`zchg_store_put_phi_own`), and numbers are formatted and parsed without `printf`/`strtod` where the result is provably the same (checked against them on millions of random values).

### Not in v0.3

Subqueries, `UNION`, views, triggers, secondary indexes, `UNIQUE`/`CHECK` constraints, composite primary keys, more than one `REFERENCES` column per table, `ROLLBACK` (frames are appended as they are written, so there is nothing to roll back to; `BEGIN`/`COMMIT` are accepted and `COMMIT` flushes), concurrent writers. Statements using these fail with a plain error rather than being ignored.

## Signing (v0.3: no OpenSSL)

Frames are signed with `hdgl_phimix2` — the keyed mix from ZCHG-hole's substrate (`include/hdgl_substrate.h`, `include/hdgl_phimix.h`): key and data words are added into the ring register `(a, b)`, which takes a `SCALE_PHI` step per word, and folded into the Lucas tower `s → s² − 2 mod 2⁶¹ − 1`; 20 output bytes are read off further tower steps. Plainly: it is a digital checksum keyed by a shared secret, built from the substrate's own operators, not a cryptographic hash.

- On write: frame is signed.
- On boot scan: frames whose signature does not match are skipped (a wrong secret loads nothing; a flipped byte drops that one frame).

### Moving a v0.2 store to v0.3

v0.2 stores were signed with HMAC-SHA256, which v0.3 no longer contains, so v0.3 cannot check those signatures and skips the frames. `hdgl_resign` copies a v0.2 store and signs every frame again:

```bash
make resign
./hdgl_resign ./old_store ./new_store my-secret
```

It **trusts** the old frames as they are (it cannot verify them), so run it only on a store you know is yours and intact. The old directory is never written to.

## Building

Requires: GCC or Clang. Nothing else for the library, shell, tests or re-sign tool. `libsqlite3-dev` is needed only for the SQLite comparison benchmarks and the SQLite import/export tools.

```bash
make               # libhdglsql.a
make shared        # libhdglsql.so
make shell         # ./hdglsql
make test          # store smoke test
make test-sql      # SQL layer tests (77 checks)
make resign        # ./hdgl_resign
make bench         # raw store API throughput
make bench-sql     # the same SQL through HDGL-SQL and SQLite (needs libsqlite3-dev)
make bench-sqlite  # SQLite C API benchmark
make migrate       # hdgl_from_sqlite  (needs libsqlite3-dev)
make migrate-back  # hdgl_to_sqlite    (needs libsqlite3-dev)
make clean
```

## Performance (v0.3 SQL vs SQLite SQL)

`make bench-sql`: the same SQL through HDGL-SQL and the SQLite C API, both as SQL text per call (`hdgl_exec` / `sqlite3_exec`) and as prepared statements on both sides (`hdgl_prepare` / `sqlite3_prepare_v2`). 100 k users + 300 k posts. SQLite 3.45.1 in WAL mode, `synchronous=NORMAL`, 64 MB cache; HDGL-SQL signs every frame and writes each statement's frames before returning. Median of 5 runs on a shared 4-vCPU Xeon @ 2.3 GHz VM (single runs move ±20 % there). Scan and join are prepared on both sides.

| Workload | SQLite 3.45.1 | HDGL-SQL v0.3 | |
|----------|---------------|---------------|--|
| `INSERT`, 100 rows per statement (SQL text) | 881 k rows/s | 1.07 M rows/s | **HDGL 1.2×** |
| `SELECT name, age FROM users WHERE id = ?`, prepared | 863 k q/s | 1.13 M q/s | **HDGL 1.3×** |
| same, SQL text each call | 370 k q/s | 551 k q/s | **HDGL 1.5×** |
| `UPDATE users SET age = age + 1 WHERE id = ?`, prepared | 102 k q/s | 278 k q/s | **HDGL 2.7×** |
| `COUNT/AVG ... WHERE age > ? AND city = ?` over 100 k rows | 4.4 ms | 1.3 ms | **HDGL 3.4×** |
| 300 k-row join on primary key + `GROUP BY` | 164 ms | 67 ms | **HDGL 2.4×** |
| one `UPDATE` by key, then the scan above, repeated | 4.5 ms per pair | 1.2 ms per pair | **HDGL 3.6×** |

Plainly: key reads and writes are one hash probe plus an appended frame. Scans and joins read column snapshots kept current from the store's change log. Inserts skip the parser for plain literals and sign frames four at a time. What this does not show: the first scan of a table after opening (or after a very large batch of changes) builds its snapshot, which costs about one ordinary row-by-row scan; and snapshots take memory (about 32 bytes per column per row, plus the text).

## SQLite Compatibility

HDGL-SQL speaks a SQL dialect close to SQLite's (above), but it is **not** a drop-in SQLite: it does not implement the SQLite C API (`hdgl_exec` has the same shape as `sqlite3_exec`, that is all), does not read or write SQLite files, and covers a subset of the language. Underneath, records are still addressed by phi-tau geometric hash, stored in append-only strand logs, and reachable by key, type, or lattice ancestry through the raw API.

## What This Repository Is

This repository is the canonical HDGL-SQL storage engine — a self-contained library that builds to `libhdglsql.a` (static) or `libhdglsql.so` (shared) using the included Makefile.

Source files:

- `include/hdgl_sql.h`, `src/hdgl_sql.c` — v0.3 SQL front end (tokenizer, parser, planner, executor)
- `include/zchg_core.h` — frame protocol, frame header struct, signing declarations
- `include/zchg_lattice.h` — phi-spiral routing and EMA API declarations
- `include/zchg_store.h` — full store API, record types, strand signal types
- `include/hdgl_substrate.h`, `src/hdgl_substrate.c` — the HDGL substrate register (from ZCHG-hole)
- `include/hdgl_phimix.h`, `src/hdgl_phimix.c` — keyed phi-mix used to sign frames (from ZCHG-hole)
- `src/zchg_frame.c` — frame serialization, sign/verify
- `src/zchg_lattice.c` — phi-tau hash, strand routing, EMA, provisioner pipeline
- `src/zchg_store.c` — strand files, append-only write path, boot-scan, in-memory lattice index, per-table row lists
- `tools/hdglsql.c` — the shell; `tools/hdgl_resign.c` — v0.2 → v0.3 re-sign
- `tests/test_sql.c` — SQL layer tests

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
cc -O3 -Iinclude -c src/*.c        # hdgl_substrate, hdgl_phimix, zchg_frame, zchg_lattice, zchg_store, hdgl_sql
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

These are the v0.2 numbers for the raw C API (no SQL parsing, no row decoding). Note the SQLite column here ran real SQL while the HDGL column called `put/get/scan` directly, so it is not like-for-like; the v0.3 SQL-vs-SQL table above is. v0.3 signs with the phi-mix instead of HMAC-SHA256.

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
