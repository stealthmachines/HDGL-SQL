#!/bin/sh
# amalgamate.sh OUTDIR - HDGL-SQL as one C file, the way SQLite ships:
#   OUTDIR/sqlite3.c  every source of the library plus the sqlite3 C API
#   OUTDIR/sqlite3.h  the sqlite3 C API header
# Builds that compile SQLite from its amalgamation (better-sqlite3, sqlite-jdbc,
# SQLitePCLRaw's e_sqlite3, sql.js, ...) compile HDGL-SQL instead when given
# these two files. Needs only sh, sed and cat.
set -e
OUT=${1:-dist/amalgamation}
mkdir -p "$OUT"
strip_local() { tr -d '\r' < "$1" | sed -e '/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\(zchg_\|hdgl_\|sqlite3\.h\)/d'; }
{
  echo "/* sqlite3.c - HDGL-SQL $(sed -n 's/.*SQLITE_SOURCE_ID *"\(.*\)".*/\1/p' include/compat/sqlite3.h), as one file (tools/amalgamate.sh) */"
  echo '#if !defined(_WIN32) && !defined(_GNU_SOURCE)'
  echo '#define _GNU_SOURCE'
  echo '#endif'
  for h in include/compat/sqlite3.h include/zchg_core.h include/zchg_lattice.h include/zchg_store.h include/hdgl_phimix.h include/hdgl_port.h include/hdgl_sql.h; do
    echo "/* ---- $h ---- */"; strip_local "$h"
  done
  for c in src/hdgl_phimix.c src/zchg_frame.c src/zchg_lattice.c src/zchg_store.c src/hdgl_sql.c src/hdgl_sqlite3.c; do
    echo "/* ---- $c ---- */"; strip_local "$c"
  done
} > "$OUT/sqlite3.c"
tr -d '\r' < include/compat/sqlite3.h > "$OUT/sqlite3.h"
echo "Built: $OUT/sqlite3.c ($(wc -l < "$OUT/sqlite3.c") lines), $OUT/sqlite3.h"
