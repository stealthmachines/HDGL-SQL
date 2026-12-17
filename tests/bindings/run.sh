#!/bin/sh
# Run SQLite language bindings on real SQLite and on HDGL-SQL; the output must match.
#
#   sh tests/bindings/run.sh [binding ...]
#
# Bindings: python php ruby go rust dotnet cpp java node wasm sqljs (default: all).
# A binding whose toolchain is missing is reported as "skipped", never as passed.
#
# Each one runs the same script twice: once as installed (system libsqlite3) and
# once with LD_LIBRARY_PATH pointing at HDGL-SQL's drop-in libsqlite3.so.0.
# The HDGL-SQL run must create a store directory (strand files + signs.hdgl):
# that proves the binding really ran on HDGL-SQL and not on SQLite.
#
# Environment:
#   HDGL_LIB      folder with HDGL-SQL's libsqlite3.so.0 + libsqlite3.so (default: sqlite3/, from `make sqlite3`)
#   WORK          scratch folder (default: /tmp/hdgl-bindings)
#   SQLITECPP     a SQLiteCpp checkout                      (cpp)
#   SQLITE_JDBC   folder with sqlite-jdbc.jar (+ slf4j jars) and the sqlite-jdbc source tree as src/   (java)
#   BSQ_REAL      better-sqlite3 built with its own SQLite   (node)
#   BSQ_HDGL      better-sqlite3 built from dist/amalgamation: npx node-gyp rebuild --release --sqlite3=<dist/amalgamation>
#   SQLJS_REAL    real sql.js dist folder (npm sql.js)       (sqljs)
#   SQLJS_HDGL    sql.js built here: make sqljs SQLJS=<checkout>   (default: dist/sqljs)
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
LIB=${HDGL_LIB:-$ROOT/sqlite3}
W=${WORK:-/tmp/hdgl-bindings}
mkdir -p "$W"
PASS=0; FAIL=0; SKIP=0

have() { command -v "$1" >/dev/null 2>&1; }
skip() { echo "$1: skipped ($2)"; SKIP=$((SKIP + 1)); }
fresh() { n=$W/$1.$$.$(date +%s%N); echo "$n"; }

# compare NAME CMD...: CMD gets the database path as its last argument
compare() {
    name=$1; shift
    r=$(fresh "$name.real"); h=$(fresh "$name.hdgl")
    "$@" "$r" > "$W/$name.real.txt" 2> "$W/$name.real.err"
    LD_LIBRARY_PATH=$LIB "$@" "$h" > "$W/$name.hdgl.txt" 2> "$W/$name.hdgl.err"
    verdict "$name" "$h"
}
verdict() {
    name=$1; h=$2
    if [ -n "$h" ] && [ ! -f "$h/signs.hdgl" ]; then
        echo "$name: FAIL (no HDGL-SQL store at $h: the binding did not load HDGL-SQL)"; FAIL=$((FAIL + 1)); return
    fi
    if [ ! -s "$W/$name.hdgl.txt" ]; then
        echo "$name: FAIL (no output)"; head -5 "$W/$name.hdgl.err"; FAIL=$((FAIL + 1)); return
    fi
    if cmp -s "$W/$name.real.txt" "$W/$name.hdgl.txt"; then
        echo "$name: SAME ($(wc -l < "$W/$name.hdgl.txt") lines)"; PASS=$((PASS + 1))
    else
        echo "$name: DIFF"; diff "$W/$name.real.txt" "$W/$name.hdgl.txt" | head -10; FAIL=$((FAIL + 1))
    fi
}

b_python() {   # a python whose sqlite3 module loads libsqlite3.so.0 (not one with SQLite built in)
    PY=""
    for p in ${PYTHON:-python3.13 python3.12 python3.11 /usr/bin/python3 python3}; do
        q=$(command -v "$p") || continue
        m=$("$q" -c 'import _sqlite3; print(_sqlite3.__file__)' 2>/dev/null) || continue
        ldd "$m" 2>/dev/null | grep -q 'libsqlite3\.so' && { PY=$q; break; }
    done
    [ -n "$PY" ] || { skip python "no python3 whose sqlite3 module links libsqlite3.so.0"; return; }
    export HDGL_KEEP=1; compare python "$PY" "$ROOT/tests/py_sqlite3_compat.py"; }

b_php() { have php && php -m 2>/dev/null | grep -qi '^sqlite3$' || { skip php "no php with the sqlite3 + pdo_sqlite extensions"; return; }
    compare php php "$HERE/php.php"; }

b_ruby() { have ruby && ruby -e 'require "sqlite3"' 2>/dev/null || { skip ruby "no ruby sqlite3 gem (install it with --enable-system-libraries)"; return; }
    compare ruby ruby "$HERE/ruby.rb"; }

b_go() { have go || { skip go "no go"; return; }
    (cd "$HERE/go" && go build -tags libsqlite3 -o "$W/go_bin" .) > "$W/go.build" 2>&1 || { echo "go: FAIL (build)"; tail -5 "$W/go.build"; FAIL=$((FAIL + 1)); return; }
    compare go "$W/go_bin"; }

b_rust() { have cargo || { skip rust "no cargo"; return; }
    cargo build -q --release --manifest-path "$HERE/rust/Cargo.toml" --target-dir "$W/rust" > "$W/rust.build" 2>&1 || { echo "rust: FAIL (build)"; tail -5 "$W/rust.build"; FAIL=$((FAIL + 1)); return; }
    compare rust "$W/rust/release/brs"; }

b_dotnet() { have dotnet || { skip dotnet "no dotnet SDK"; return; }
    mkdir -p "$W/dotnet-src" && cp "$HERE/dotnet/dotnet.csproj" "$HERE/dotnet/Program.cs" "$W/dotnet-src/"   # build outside the source tree
    dotnet build -c Release -o "$W/dotnet" "$W/dotnet-src/dotnet.csproj" > "$W/dotnet.build" 2>&1 || { echo "dotnet: FAIL (build)"; tail -5 "$W/dotnet.build"; FAIL=$((FAIL + 1)); return; }
    compare dotnet dotnet "$W/dotnet/dotnet.dll"
    echo "  dotnet library line: real $(cat "$W/dotnet.real.err") / HDGL-SQL $(cat "$W/dotnet.hdgl.err")"; }

b_cpp() { [ -n "${SQLITECPP:-}" ] && [ -d "$SQLITECPP/src" ] && have g++ || { skip cpp "set SQLITECPP to a SQLiteCpp checkout"; return; }
    g++ -std=c++17 -O1 -I"$SQLITECPP/include" "$HERE/cpp/b.cpp" "$SQLITECPP"/src/*.cpp -lsqlite3 -o "$W/cpp_bin" > "$W/cpp.build" 2>&1 || { echo "cpp: FAIL (build)"; tail -5 "$W/cpp.build"; FAIL=$((FAIL + 1)); return; }
    compare cpp "$W/cpp_bin"; }

b_java() { J=${SQLITE_JDBC:-}
    [ -n "$J" ] && [ -f "$J/sqlite-jdbc.jar" ] && [ -f "$J/src/main/java/org/sqlite/core/NativeDB.c" ] && have javac || { skip java "set SQLITE_JDBC (sqlite-jdbc.jar + its source as src/)"; return; }
    JH=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
    mkdir -p "$W/java/h" "$W/java/cls"
    # sqlite-jdbc's own JNI glue, linked against the system's libsqlite3 (so LD_LIBRARY_PATH can swap it)
    javac -h "$W/java/h" -d "$W/java/cls" -cp "$J/sqlite-jdbc.jar" "$J/src/main/java/org/sqlite/core/NativeDB.java" > "$W/java.build" 2>&1 &&
    cp "$W/java/h/org_sqlite_core_NativeDB.h" "$W/java/h/NativeDB.h" &&
    gcc -shared -fPIC -O1 -I"$W/java/h" -I"$JH/include" -I"$JH/include/linux" -I"$ROOT/include/compat" \
        "$J/src/main/java/org/sqlite/core/NativeDB.c" -lsqlite3 -o "$W/java/libsqlitejdbc.so" >> "$W/java.build" 2>&1 &&
    javac -cp "$J/*" -d "$W/java" "$HERE/java/B.java" >> "$W/java.build" 2>&1 || { echo "java: FAIL (build)"; tail -5 "$W/java.build"; FAIL=$((FAIL + 1)); return; }
    compare java java -Dorg.sqlite.lib.path="$W/java" -Dorg.sqlite.lib.name=libsqlitejdbc.so -cp "$J/*:$W/java" B; }

b_node() { [ -n "${BSQ_REAL:-}" ] && [ -n "${BSQ_HDGL:-}" ] && have node || { skip node "set BSQ_REAL and BSQ_HDGL (better-sqlite3 builds)"; return; }
    r=$(fresh node.real); h=$(fresh node.hdgl)
    BSQ=$BSQ_REAL node "$HERE/node/b.js" "$r" > "$W/node.real.txt" 2> "$W/node.real.err"
    BSQ=$BSQ_HDGL node "$HERE/node/b.js" "$h" > "$W/node.hdgl.txt" 2> "$W/node.hdgl.err"
    verdict node "$h"; }

b_wasm() { [ -f "$ROOT/dist/wasm/hdgl-sqlite3.single.js" ] && have node || { skip wasm "make wasm (needs emcc) and node"; return; }
    node "$HERE/wasm/t.js" "$ROOT/dist/wasm" > "$W/wasm.hdgl.txt" 2> "$W/wasm.hdgl.err"
    cp "$HERE/wasm/expected.txt" "$W/wasm.real.txt"      # no SQLite build of this API to compare: a fixed answer
    verdict wasm ""; }

b_sqljs() { H=${SQLJS_HDGL:-$ROOT/dist/sqljs}
    [ -n "${SQLJS_REAL:-}" ] && [ -f "$H/sql-wasm.js" ] && have node || { skip sqljs "set SQLJS_REAL (npm sql.js dist) and make sqljs"; return; }
    SQLJS=$SQLJS_REAL node "$HERE/sqljs/t.js" > "$W/sqljs.real.txt" 2> "$W/sqljs.real.err"
    SQLJS=$H node "$HERE/sqljs/t.js" > "$W/sqljs.hdgl.txt" 2> "$W/sqljs.hdgl.err"
    verdict sqljs ""; }

[ -f "$LIB/libsqlite3.so.0" ] || { echo "no $LIB/libsqlite3.so.0: run make sqlite3 (or set HDGL_LIB)"; exit 1; }
for b in ${@:-python php ruby go rust dotnet cpp java node wasm sqljs}; do "b_$b"; done
echo "bindings: $PASS same, $FAIL failed, $SKIP skipped"
[ "$FAIL" -eq 0 ]
