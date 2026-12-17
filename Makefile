# HDGL-SQL v0.5 — Strand-Native Persistent Store + SQL layer
#
# Targets:
#   make             - build static library (libhdglsql.a)
#   make shared      - build shared library (libhdglsql.so)
#   make test        - build and run smoke test
#   make clean       - remove build artifacts
#   make help        - show this help

CC        = gcc
CFLAGS    = -Wall -Wextra -O3 -march=native -std=c11 -fPIC
LDFLAGS   = -lm -pthread

SRCDIR    = src
INCDIR    = include
OBJDIR    = obj

SOURCES   = $(SRCDIR)/hdgl_phimix.c \
            $(SRCDIR)/zchg_frame.c \
            $(SRCDIR)/zchg_lattice.c \
            $(SRCDIR)/zchg_store.c \
            $(SRCDIR)/hdgl_sql.c

HEADERS   = $(INCDIR)/zchg_core.h \
            $(INCDIR)/hdgl_phimix.h \
            $(INCDIR)/hdgl_sql.h \
            $(INCDIR)/zchg_lattice.h \
            $(INCDIR)/zchg_store.h \
            $(INCDIR)/hdgl_port.h

OBJECTS   = $(SOURCES:$(SRCDIR)/%.c=$(OBJDIR)/%.o)

LIB_STATIC  = libhdglsql.a
LIB_SHARED  = libhdglsql.so

# ============================================================================
# Default: static library
# ============================================================================

BENCH_SRC        = bench_store.c
BENCH_BIN        = bench_store
BENCH_SQLITE_SRC = bench_sqlite.c
BENCH_SQLITE_BIN = bench_sqlite
MIGRATE_SRC      = hdgl_from_sqlite.c
MIGRATE_BIN      = hdgl_from_sqlite
MIGRATE_BACK_SRC = hdgl_to_sqlite.c
MIGRATE_BACK_BIN = hdgl_to_sqlite

.PHONY: amalgamation elf elf-arm64 windows wasm sqljs dist all shared test test-sql test-seal test-tier test-tier-tsan asm test-asm test-asm-sql test-asm-prep sqlite3 test-sqlite3-py test-sqlite3-c bench-asm bench-sign bench-tier metal-extract shell resign bench-sql bench bench-sqlite migrate migrate-back clean help

all: $(OBJDIR) $(LIB_STATIC)
	@echo "Built: $(LIB_STATIC)"

$(LIB_STATIC): $(OBJECTS)
	ar rcs $@ $^
	@echo "Archived: $@"

$(OBJDIR):
	@mkdir -p $(OBJDIR)

$(OBJDIR)/%.o: $(SRCDIR)/%.c $(HEADERS)
	$(CC) $(CFLAGS) -I$(INCDIR) -c -o $@ $<
	@echo "Compiled: $<"

# ============================================================================
# Shared library
# ============================================================================

shared: $(OBJDIR) $(LIB_SHARED)

# ============================================================================
# The sqlite3 C API on HDGL-SQL: a drop-in libsqlite3.so.0
# ============================================================================
# sqlite3/libsqlite3.so.0 (+ libsqlite3.so link): put that folder first on
# LD_LIBRARY_PATH and programs or bindings that link the system sqlite3 run on
# HDGL-SQL. sqlite3/libhdgl_sqlite3.a links it in statically.
SQLITE3_DIR = sqlite3
sqlite3: $(OBJDIR) $(OBJECTS) src/hdgl_sqlite3.c include/compat/sqlite3.h
	@mkdir -p $(SQLITE3_DIR)
	$(CC) $(CFLAGS) -I$(INCDIR)/compat -I$(INCDIR) -c src/hdgl_sqlite3.c -o $(OBJDIR)/hdgl_sqlite3.o
	$(CC) -shared -Wl,-soname,libsqlite3.so.0 -o $(SQLITE3_DIR)/libsqlite3.so.0 $(OBJDIR)/hdgl_sqlite3.o $(OBJECTS) $(LDFLAGS)
	@ln -sf libsqlite3.so.0 $(SQLITE3_DIR)/libsqlite3.so
	ar rcs $(SQLITE3_DIR)/libhdgl_sqlite3.a $(OBJDIR)/hdgl_sqlite3.o $(OBJECTS)
	@cp include/compat/sqlite3.h $(SQLITE3_DIR)/sqlite3.h
	@echo "Built: $(SQLITE3_DIR)/libsqlite3.so.0 (the sqlite3 C API on HDGL-SQL), libhdgl_sqlite3.a, sqlite3.h"

# Python's own sqlite3 module, on real SQLite and on HDGL-SQL: same output
PY3 ?= $(shell for p in python3.13 python3.12 python3.11 python3; do q=$$(command -v $$p) && $$q -c "import _sqlite3,sys; sys.exit(0 if hasattr(_sqlite3,'__file__') else 1)" 2>/dev/null && echo $$q && break; done)
test-sqlite3-py: sqlite3
	@test -n "$(PY3)" || (echo "needs a python3 whose sqlite3 module links libsqlite3.so.0"; exit 1)
	@$(PY3) tests/py_sqlite3_compat.py /tmp/hdgl_pyc_real.db > /tmp/hdgl_pyc_real.txt 2>&1
	@LD_LIBRARY_PATH=$(CURDIR)/$(SQLITE3_DIR) $(PY3) -c "import sqlite3,sys; print('python', sys.version.split()[0], 'sqlite3 module, library reports', sqlite3.sqlite_version)"
	@LD_LIBRARY_PATH=$(CURDIR)/$(SQLITE3_DIR) ldd $$($(PY3) -c "import _sqlite3; print(_sqlite3.__file__)") | grep sqlite
	@LD_LIBRARY_PATH=$(CURDIR)/$(SQLITE3_DIR) $(PY3) tests/py_sqlite3_compat.py /tmp/hdgl_pyc_hdgl.db > /tmp/hdgl_pyc_hdgl.txt 2>&1
	@diff /tmp/hdgl_pyc_real.txt /tmp/hdgl_pyc_hdgl.txt && echo "Python sqlite3 on HDGL-SQL: $$(grep -c . /tmp/hdgl_pyc_hdgl.txt) lines, the same as on SQLite. PASS" || (echo "Python sqlite3 compat FAIL"; exit 1)

# a C program for the sqlite3 C API, built against SQLite and against HDGL-SQL: same output
test-sqlite3-c: sqlite3 tests/test_sqlite3_api.c
	$(CC) $(CFLAGS) -o test_sqlite3_real tests/test_sqlite3_api.c -lsqlite3
	$(CC) $(CFLAGS) -I$(SQLITE3_DIR) -o test_sqlite3_hdgl tests/test_sqlite3_api.c $(SQLITE3_DIR)/libhdgl_sqlite3.a $(LDFLAGS)
	@./test_sqlite3_real /tmp/hdgl_capi_real.db > /tmp/hdgl_capi_real.txt 2>&1
	@HDGL_QUIET=1 ./test_sqlite3_hdgl /tmp/hdgl_capi_hdgl.db > /tmp/hdgl_capi_hdgl.txt 2>&1
	@diff /tmp/hdgl_capi_real.txt /tmp/hdgl_capi_hdgl.txt && echo "sqlite3 C API on HDGL-SQL: $$(grep -c . /tmp/hdgl_capi_hdgl.txt) lines, the same as on SQLite. PASS" || (echo "sqlite3 C API compat FAIL"; exit 1)

$(LIB_SHARED): $(OBJECTS)
	$(CC) -shared -o $@ $^ $(LDFLAGS)
	@echo "Built: $@"

# ============================================================================
# Smoke test — open a store, put, get, close
# ============================================================================

TEST_SRC  = test_smoke.c
TEST_BIN  = test_smoke

test: all $(TEST_SRC)
	$(CC) $(CFLAGS) -I$(INCDIR) -o $(TEST_BIN) $(TEST_SRC) $(LIB_STATIC) $(LDFLAGS)
	@echo "Running smoke test..."
	@./$(TEST_BIN) && echo "PASS" || echo "FAIL"
	@rm -f $(TEST_BIN)

$(TEST_SRC):
	@printf '#define _POSIX_C_SOURCE 200809L\n#include "zchg_store.h"\n#include <stdio.h>\n#include <string.h>\n#include <stdlib.h>\nint main(void) {\n    zchg_store_t s;\n    system("rm -rf /tmp/hdglsql_smoke");\n    if (zchg_store_open(&s, "/tmp/hdglsql_smoke", "test-secret", 11) != 0) return 1;\n    const char *json = "{\\"x\\":1}";\n    if (zchg_store_put(&s, "k:1", "t", NULL, json, strlen(json)) != 0) return 1;\n    zchg_store_record_t *r = zchg_store_get(&s, "k:1");\n    if (!r || strcmp(r->payload, json) != 0) return 1;\n    zchg_store_flush(&s); zchg_store_close(&s);\n    system("rm -rf /tmp/hdglsql_smoke");\n    system("rm -rf /tmp/hdglsql_smoke64");\n    if (zchg_store_open_ex(&s, "/tmp/hdglsql_smoke64", "test-secret", 11, 64, 8192, 0, 1) != 0) return 1;\n    for (int i = 0; i < 200; i++) { char k[32]; snprintf(k, sizeof(k), "key:%%d", i); if (zchg_store_put(&s, k, "t", NULL, "{\\"n\\":1}", 7) != 0) return 1; }\n    if (s.strand_count != 64) return 1;\n    if (s.index_used != 200) return 1;\n    zchg_store_flush(&s); zchg_store_close(&s);\n    system("rm -rf /tmp/hdglsql_smoke64");\n    system("rm -rf /tmp/hdglsql_shard1");\n    uint32_t sh = zchg_store_shard_of("k:1", 2);\n    uint32_t other = 1 - sh;\n    if (zchg_store_open_ex(&s, "/tmp/hdglsql_shard1", "sec", 3, 8, 0, other, 2) != 0) return 1;\n    if (zchg_store_put(&s, "k:1", "t", NULL, "{\\"a\\":1}", 7) != ZCHG_ERR_WRONG_SHARD) return 1;\n    zchg_store_close(&s);\n    system("rm -rf /tmp/hdglsql_shard1");\n    return 0;\n}\n' > $@

# ============================================================================
# SQL shell, SQL tests, v0.2 / v0.3-branch -> v0.4 re-sign tool
# ============================================================================

SHELL_BIN  = hdglsql
RESIGN_BIN = hdgl_resign

shell: all tools/hdglsql.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o $(SHELL_BIN) tools/hdglsql.c $(LIB_STATIC) $(LDFLAGS)
	@echo "Built: $(SHELL_BIN)   usage: ./$(SHELL_BIN) [-key SECRET] DIR"

test-sql: all tests/test_sql.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o test_sql tests/test_sql.c $(LIB_STATIC) $(LDFLAGS)
	@./test_sql && echo "SQL tests PASS" || (echo "SQL tests FAIL"; exit 1)
	@rm -f test_sql

# ============================================================================
# Hand-written x86-64 store (asm/hdgl_store.asm, NASM): hosted build + proof
# ============================================================================
ASM_OBJ = obj/hdgl_store_asm.o

asm: $(ASM_OBJ)

$(ASM_OBJ): asm/hdgl_store.asm asm/hdgl_sql.asm | $(OBJDIR)
	nasm -f elf64 -Wall -Iasm/ -o $@ $<

test-asm: all $(ASM_OBJ) tests/test_asm.c
	$(CC) -O2 -std=c11 -I$(INCDIR) -o test_asm tests/test_asm.c $(ASM_OBJ) $(LIB_STATIC) $(LDFLAGS) -Wl,--wrap=clock_gettime
	@./test_asm 9 && echo "asm tests PASS (byte-identical to C)" || (echo "asm tests FAIL"; exit 1)
	@rm -f test_asm

test-asm-sql: all $(ASM_OBJ) tests/test_asm_sql.c
	$(CC) -O2 -std=c11 -I$(INCDIR) -o test_asm_sql tests/test_asm_sql.c $(ASM_OBJ) $(LIB_STATIC) $(LDFLAGS) -Wl,--wrap=clock_gettime
	@./test_asm_sql 12 600 && echo "asm SQL tests PASS (same answers and rows as the C front end)" || (echo "asm SQL tests FAIL"; exit 1)
	@rm -f test_asm_sql

test-asm-prep: all $(ASM_OBJ) tests/test_asm_prep.c
	$(CC) -O2 -std=c11 -I$(INCDIR) -o test_asm_prep tests/test_asm_prep.c $(ASM_OBJ) $(LIB_STATIC) $(LDFLAGS) -Wl,--wrap=clock_gettime
	@./test_asm_prep 12 600 && echo "asm prepared statement tests PASS (same rows and files as C prepared statements)" || (echo "asm prepared statement tests FAIL"; exit 1)
	@BENCH=1 ./test_asm_prep
	@rm -f test_asm_prep

metal-extract: tools/hdgl_metal_extract.c
	$(CC) $(CFLAGS) -o hdgl_metal_extract tools/hdgl_metal_extract.c

bench-asm: all $(ASM_OBJ) tests/bench_asm.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o bench_asm tests/bench_asm.c $(ASM_OBJ) $(LIB_STATIC) $(LDFLAGS)
	@./bench_asm

test-seal: all tests/test_seal.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o test_seal tests/test_seal.c $(LIB_STATIC) $(LDFLAGS)
	@./test_seal && echo "Seal tests PASS" || (echo "Seal tests FAIL"; exit 1)
	@rm -f test_seal

test-tier: all tests/test_tier.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o test_tier tests/test_tier.c $(LIB_STATIC) $(LDFLAGS)
	@./test_tier && echo "Tier tests PASS" || (echo "Tier tests FAIL"; exit 1)
	@rm -f test_tier

# the same, every source built with ThreadSanitizer (the epochs: one writer, four readers)
test-tier-tsan: tests/test_tier.c
	$(CC) -O1 -g -std=c11 -fsanitize=thread -I$(INCDIR) -o test_tier_tsan tests/test_tier.c src/zchg_store.c src/zchg_frame.c src/zchg_lattice.c src/hdgl_phimix.c src/hdgl_sql.c $(LDFLAGS)
	@TSAN_OPTIONS=halt_on_error=1 ./test_tier_tsan && echo "Tier tests under ThreadSanitizer PASS" || (echo "Tier tests under ThreadSanitizer FAIL"; exit 1)
	@rm -f test_tier_tsan

bench-tier: all tests/bench_tier.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o bench_tier tests/bench_tier.c $(LIB_STATIC) $(LDFLAGS)
	@./bench_tier
	@rm -f bench_tier

bench-sign: all bench_sign.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o bench_sign bench_sign.c $(LIB_STATIC) $(LDFLAGS)
	@./bench_sign

bench-sql: all bench_sql.c
	$(CC) $(CFLAGS) -I$(INCDIR) -o bench_sql bench_sql.c $(LIB_STATIC) $(LDFLAGS) -lsqlite3
	@./bench_sql

resign: tools/hdgl_resign.c all
	$(CC) $(CFLAGS) -I$(INCDIR) -o $(RESIGN_BIN) tools/hdgl_resign.c $(LIB_STATIC) $(LDFLAGS)
	@echo "Built: $(RESIGN_BIN)   usage: ./$(RESIGN_BIN) OLD_DIR NEW_DIR NEW_SECRET"

# ============================================================================
# Clean
# ============================================================================

clean:
	@rm -rf $(OBJDIR) $(LIB_STATIC) $(LIB_SHARED) $(TEST_BIN) $(TEST_SRC) \
	        $(BENCH_BIN) $(BENCH_SQLITE_BIN) $(MIGRATE_BIN) $(MIGRATE_BACK_BIN) \
	        $(SHELL_BIN) $(RESIGN_BIN) test_sql test_sqlite3_real test_sqlite3_hdgl bench_sql bench_sign bench_asm test_asm test_asm_sql test_asm_prep hdgl_metal_extract $(SQLITE3_DIR) $(DIST)
	@echo "Cleaned"

# ============================================================================
# Portable builds: one file (amalgamation), Linux ELF, Windows .exe/.dll, WASM
# Built for the baseline CPU of each target (no -march=native), from the
# one-file sqlite3.c, so every target compiles exactly the same code.
# ============================================================================
DIST       = dist
AMAL       = $(DIST)/amalgamation
PORTFLAGS  = -O2 -std=c11 -Wall -Wextra
MINGW     ?= x86_64-w64-mingw32-
ARM64     ?= aarch64-linux-gnu-
EMCC      ?= emcc
ALL_SRC    = $(SOURCES) $(SRCDIR)/hdgl_sqlite3.c $(HEADERS) $(INCDIR)/compat/sqlite3.h tools/amalgamate.sh

amalgamation: $(AMAL)/sqlite3.c
$(AMAL)/sqlite3.c: $(ALL_SRC)
	@sh tools/amalgamate.sh $(AMAL)

# Linux x86-64 ELF: static shell and re-sign tool, libsqlite3.so.0 drop-in, static library
elf: $(AMAL)/sqlite3.c tools/hdglsql.c tools/hdgl_resign.c
	@mkdir -p $(DIST)/linux-x86_64
	$(CC) $(PORTFLAGS) -march=x86-64 -fPIC -c $(AMAL)/sqlite3.c -o $(DIST)/linux-x86_64/hdgl.o
	$(CC) $(PORTFLAGS) -march=x86-64 -static -I$(INCDIR) -o $(DIST)/linux-x86_64/hdglsql tools/hdglsql.c $(DIST)/linux-x86_64/hdgl.o -lm -pthread
	$(CC) $(PORTFLAGS) -march=x86-64 -static -I$(INCDIR) -o $(DIST)/linux-x86_64/hdgl_resign tools/hdgl_resign.c $(DIST)/linux-x86_64/hdgl.o -lm -pthread
	$(CC) -shared -Wl,-soname,libsqlite3.so.0 -o $(DIST)/linux-x86_64/libsqlite3.so.0 $(DIST)/linux-x86_64/hdgl.o -lm -pthread
	@ln -sf libsqlite3.so.0 $(DIST)/linux-x86_64/libsqlite3.so
	ar rcs $(DIST)/linux-x86_64/libhdglsql.a $(DIST)/linux-x86_64/hdgl.o
	@cp $(AMAL)/sqlite3.h $(DIST)/linux-x86_64/ && rm -f $(DIST)/linux-x86_64/hdgl.o
	@echo "Built: $(DIST)/linux-x86_64 (hdglsql, hdgl_resign: static ELF; libsqlite3.so.0; libhdglsql.a; sqlite3.h)"

# Linux arm64 ELF (cross gcc: $(ARM64)gcc)
elf-arm64: $(AMAL)/sqlite3.c tools/hdglsql.c tools/hdgl_resign.c
	@mkdir -p $(DIST)/linux-arm64
	$(ARM64)gcc $(PORTFLAGS) -fPIC -c $(AMAL)/sqlite3.c -o $(DIST)/linux-arm64/hdgl.o
	$(ARM64)gcc $(PORTFLAGS) -static -I$(INCDIR) -o $(DIST)/linux-arm64/hdglsql tools/hdglsql.c $(DIST)/linux-arm64/hdgl.o -lm -pthread
	$(ARM64)gcc $(PORTFLAGS) -static -I$(INCDIR) -o $(DIST)/linux-arm64/hdgl_resign tools/hdgl_resign.c $(DIST)/linux-arm64/hdgl.o -lm -pthread
	$(ARM64)gcc -shared -Wl,-soname,libsqlite3.so.0 -o $(DIST)/linux-arm64/libsqlite3.so.0 $(DIST)/linux-arm64/hdgl.o -lm -pthread
	@ln -sf libsqlite3.so.0 $(DIST)/linux-arm64/libsqlite3.so
	$(ARM64)ar rcs $(DIST)/linux-arm64/libhdglsql.a $(DIST)/linux-arm64/hdgl.o
	@cp $(AMAL)/sqlite3.h $(DIST)/linux-arm64/ && rm -f $(DIST)/linux-arm64/hdgl.o
	@echo "Built: $(DIST)/linux-arm64"

# Windows x86-64 (MinGW-w64): hdglsql.exe, hdgl_resign.exe, sqlite3.dll drop-in
# (+ import library and .def). Needs only KERNEL32.dll and msvcrt.dll.
windows: $(AMAL)/sqlite3.c tools/hdglsql.c tools/hdgl_resign.c
	@mkdir -p $(DIST)/windows-x86_64
	$(MINGW)gcc $(PORTFLAGS) -D_FILE_OFFSET_BITS=64 -c $(AMAL)/sqlite3.c -o $(DIST)/windows-x86_64/hdgl.o
	$(MINGW)gcc $(PORTFLAGS) -D_FILE_OFFSET_BITS=64 -static -I$(INCDIR) -o $(DIST)/windows-x86_64/hdglsql.exe tools/hdglsql.c $(DIST)/windows-x86_64/hdgl.o -lm
	$(MINGW)gcc $(PORTFLAGS) -D_FILE_OFFSET_BITS=64 -static -I$(INCDIR) -o $(DIST)/windows-x86_64/hdgl_resign.exe tools/hdgl_resign.c $(DIST)/windows-x86_64/hdgl.o -lm
	$(MINGW)gcc -shared -static -o $(DIST)/windows-x86_64/sqlite3.dll $(DIST)/windows-x86_64/hdgl.o -lm \
	    -Wl,--out-implib,$(DIST)/windows-x86_64/libsqlite3.dll.a -Wl,--output-def,$(DIST)/windows-x86_64/sqlite3.def
	$(MINGW)strip $(DIST)/windows-x86_64/*.exe $(DIST)/windows-x86_64/sqlite3.dll
	@cp $(AMAL)/sqlite3.h $(DIST)/windows-x86_64/ && rm -f $(DIST)/windows-x86_64/hdgl.o
	@echo "Built: $(DIST)/windows-x86_64 (hdglsql.exe, hdgl_resign.exe, sqlite3.dll, libsqlite3.dll.a, sqlite3.def, sqlite3.h)"

# WebAssembly (Emscripten): the sqlite3 C API as a .wasm module plus its JS loader;
# the database lives in the module's file system (MEMFS by default).
WASM_EXPORTS = $(shell sh tools/wasm_exports.sh $(INCDIR)/compat/sqlite3.h)
wasm: $(AMAL)/sqlite3.c
	@mkdir -p $(DIST)/wasm
	$(EMCC) -O2 -std=c11 -DSQLITE_ENABLE_NORMALIZE $(AMAL)/sqlite3.c -o $(DIST)/wasm/hdgl-sqlite3.js \
	    -s MODULARIZE=1 -s EXPORT_NAME=HDGLSQL -s ALLOW_MEMORY_GROWTH=1 -s FORCE_FILESYSTEM=1 \
	    -s EXPORTED_FUNCTIONS='[$(WASM_EXPORTS)]' \
	    -s EXPORTED_RUNTIME_METHODS='["ccall","cwrap","UTF8ToString","stringToUTF8","lengthBytesUTF8","getValue","setValue","FS","addFunction","removeFunction"]' \
	    -s ALLOW_TABLE_GROWTH=1
	$(EMCC) -O2 -std=c11 -DSQLITE_ENABLE_NORMALIZE $(AMAL)/sqlite3.c -o $(DIST)/wasm/hdgl-sqlite3.single.js \
	    -s MODULARIZE=1 -s EXPORT_NAME=HDGLSQL -s ALLOW_MEMORY_GROWTH=1 -s FORCE_FILESYSTEM=1 -s SINGLE_FILE=1 \
	    -s EXPORTED_FUNCTIONS='[$(WASM_EXPORTS)]' \
	    -s EXPORTED_RUNTIME_METHODS='["ccall","cwrap","UTF8ToString","stringToUTF8","lengthBytesUTF8","getValue","setValue","FS","addFunction","removeFunction"]' \
	    -s ALLOW_TABLE_GROWTH=1
	@cp $(AMAL)/sqlite3.h $(DIST)/wasm/
	@echo "Built: $(DIST)/wasm/hdgl-sqlite3.js + hdgl-sqlite3.wasm, hdgl-sqlite3.single.js (wasm inside)"

# sql.js on HDGL-SQL: make sqljs SQLJS=<sql.js checkout>  ->  dist/sqljs/sql-wasm.js + .wasm
sqljs: $(AMAL)/sqlite3.c
	@test -n "$(SQLJS)" || { echo "usage: make sqljs SQLJS=<path to a sql.js checkout>"; exit 1; }
	EMCC=$(EMCC) sh tools/sqljs/build.sh $(SQLJS) $(DIST)/sqljs

dist: amalgamation elf windows

# ============================================================================
# Benchmark — direct library throughput, no HTTP
# ============================================================================

bench: all $(BENCH_SRC)
	$(CC) $(CFLAGS) -I$(INCDIR) -o $(BENCH_BIN) $(BENCH_SRC) $(LIB_STATIC) $(LDFLAGS)
	@echo "Running HDGL-SQL benchmark (5s per phase)..."
	@./$(BENCH_BIN)

# ============================================================================
# Benchmark — SQLite C API (WAL, no Python/GIL, apples-to-apples with bench)
# ============================================================================

bench-sqlite: $(BENCH_SQLITE_SRC)
	$(CC) $(CFLAGS) -o $(BENCH_SQLITE_BIN) $(BENCH_SQLITE_SRC) -lsqlite3
	@echo "Running SQLite C API benchmark (5s per phase)..."
	@./$(BENCH_SQLITE_BIN)

# ============================================================================
# Migration — import any SQLite table into HDGL-SQL binary strand files
# ============================================================================

migrate: all $(MIGRATE_SRC)
	$(CC) $(CFLAGS) -I$(INCDIR) -o $(MIGRATE_BIN) $(MIGRATE_SRC) \
	    $(LIB_STATIC) $(LDFLAGS) -lsqlite3
	@echo "Built: $(MIGRATE_BIN)"
	@echo "Usage: ./$(MIGRATE_BIN) <sqlite_path> <table> <key_col> <hdgl_store_dir> [secret] [strand_count]"

# ============================================================================
# Reverse migration — export HDGL-SQL store back to SQLite
# ============================================================================

migrate-back: all $(MIGRATE_BACK_SRC)
	$(CC) $(CFLAGS) -I$(INCDIR) -o $(MIGRATE_BACK_BIN) $(MIGRATE_BACK_SRC) \
	    $(LIB_STATIC) $(LDFLAGS) -lsqlite3
	@echo "Built: $(MIGRATE_BACK_BIN)"
	@echo "Usage: ./$(MIGRATE_BACK_BIN) <hdgl_store_dir> <sqlite_path> [table] [secret] [strand_count]"

# ============================================================================
# Help
# ============================================================================

help:
	@echo "HDGL-SQL v1 — Strand-Native Persistent Store"
	@echo ""
	@echo "Targets:"
	@echo "  make           Build static library (libhdglsql.a)"
	@echo "  make shared    Build shared library (libhdglsql.so)"
	@echo "  make test          Build + run smoke test (open/put/get/close)"
	@echo "  make test-sql      Build + run the SQL layer tests"
	@echo "  make test-seal     Build + run the one-seal tests (tamper, crash, old stores)"
	@echo "  make test-asm      Hand-written asm store vs C: byte-identical files, cross-open"
	@echo "  make test-asm-sql  SQL subset in asm vs the C front end: same answers, same rows"
	@echo "  make test-asm-prep asm prepared statements (prepare/bind/step/column) vs C, + key-lane speed"
	@echo "  make sqlite3       sqlite3/libsqlite3.so.0: the sqlite3 C API on HDGL-SQL (drop-in)"
	@echo "  make test-sqlite3-py  Python's sqlite3 module on SQLite and on HDGL-SQL: same output"
	@echo "  make metal-extract Tool: copy the store off an hdgl_router64 disk image for the C build"
	@echo "  make bench-asm     Raw store speed, asm vs C"
	@echo "  make shell         Build hdglsql, the sqlite3-style shell"
	@echo "  make resign        Build hdgl_resign (carry a v0.2 or v0.3-branch store to v0.4 signing)"
	@echo "  make bench-sign    One sign per statement: speed, bit statistics, cost in the store"
	@echo "  make bench-sql     Same SQL through HDGL-SQL and SQLite (needs libsqlite3-dev)"
	@echo "  make bench         Build + run HDGL-SQL throughput benchmark (direct C API)"
	@echo "  make bench-sqlite  Build + run SQLite C API benchmark (WAL, apples-to-apples)"
	@echo "  make migrate       Build hdgl_from_sqlite  (SQLite -> HDGL-SQL)"
	@echo "  make migrate-back  Build hdgl_to_sqlite    (HDGL-SQL -> SQLite)"
	@echo "  make clean         Remove build artifacts"
	@echo ""
	@echo "Integration:"
	@echo "  CFLAGS: -Iinclude"
	@echo "  LDFLAGS: libhdglsql.a -lm"
	@echo ""
	@echo "Requirements:"
	@echo "  gcc only (no OpenSSL since v0.3). libsqlite3-dev only for bench-sqlite / migrate tools."
