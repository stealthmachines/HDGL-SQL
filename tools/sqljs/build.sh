#!/bin/sh
# Build sql.js (github.com/sql-js/sql.js) on HDGL-SQL instead of SQLite.
#   sh tools/sqljs/build.sh <sql.js checkout> [out dir]
# Uses the checkout's own api.js, shell-pre/post.js and export lists unchanged,
# except three lines where sql.js treats a database as one file (open from
# bytes, export, close): those call tools/sqljs/hdgl-pack.js instead.
# Needs: emcc on PATH and `make amalgamation` done (dist/amalgamation/).
set -e
SQLJS=${1:?usage: build.sh <sql.js checkout> [out dir]}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT=${2:-$ROOT/dist/sqljs}
AMAL=$ROOT/dist/amalgamation
EMCC=${EMCC:-emcc}
[ -f "$AMAL/sqlite3.c" ] || { echo "run: make amalgamation" >&2; exit 1; }
mkdir -p "$OUT/obj"
sed -e 's|FS.createDataFile("/", this.filename, data, true, true);|hdglUnpack("/" + this.filename, data);|' \
    -e 's|FS.readFile(this.filename, { encoding: "binary" })|hdglPack("/" + this.filename)|' \
    -e 's|FS.unlink("/" + this.filename);|hdglRemove("/" + this.filename);|' \
    "$SQLJS/src/api.js" > "$OUT/obj/api.js"
for w in hdglUnpack hdglPack hdglRemove; do
    grep -q "$w(" "$OUT/obj/api.js" || { echo "this sql.js api.js has a different shape: $w not placed" >&2; exit 1; }
done
# sql.js registers its old extension-functions.c on open; HDGL-SQL has those built in.
printf '#include "sqlite3.h"\nint RegisterExtensionFunctions(sqlite3 *db) { (void)db; return SQLITE_OK; }\n' > "$OUT/obj/ext.c"
$EMCC -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_ENABLE_NORMALIZE -I"$AMAL" -c "$AMAL/sqlite3.c" -o "$OUT/obj/sqlite3.o"
$EMCC -O2 -I"$AMAL" -c "$OUT/obj/ext.c" -o "$OUT/obj/ext.o"
$EMCC -O2 -s WASM=1 -s ALLOW_MEMORY_GROWTH=1 -s ALLOW_TABLE_GROWTH=1 -s RESERVED_FUNCTION_POINTERS=64 \
    -s EXPORTED_FUNCTIONS=@"$SQLJS/src/exported_functions.json" \
    -s EXPORTED_RUNTIME_METHODS=@"$SQLJS/src/exported_runtime_methods.json" \
    -s NODEJS_CATCH_EXIT=0 -s NODEJS_CATCH_REJECTION=0 \
    "$OUT/obj/sqlite3.o" "$OUT/obj/ext.o" --pre-js "$HERE/hdgl-pack.js" --pre-js "$OUT/obj/api.js" -o "$OUT/obj/raw.js"
cat "$SQLJS/src/shell-pre.js" "$OUT/obj/raw.js" "$SQLJS/src/shell-post.js" | sed 's|raw\.wasm|sql-wasm.wasm|g' > "$OUT/sql-wasm.js"
cp "$OUT/obj/raw.wasm" "$OUT/sql-wasm.wasm"
echo "Built: $OUT/sql-wasm.js + sql-wasm.wasm (sql.js on HDGL-SQL)"
