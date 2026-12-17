#!/bin/sh
# wasm_exports.sh HEADER - the sqlite3_* functions the header declares, as
# Emscripten's EXPORTED_FUNCTIONS list ("_name",...), plus malloc and free.
grep '^SQLITE_API' "$1" | grep -o 'sqlite3_[a-z0-9_]*[(]' | tr -d '(' | grep -v win32 | sort -u |
  sed 's/.*/"_&"/' | tr '\n' ',' | sed 's/,$/,"_malloc","_free"/'
