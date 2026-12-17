# HDGL-SQL v0.3 — Strand-Native Persistent Store + SQL layer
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

SOURCES   = $(SRCDIR)/hdgl_substrate.c \
            $(SRCDIR)/hdgl_phimix.c \
            $(SRCDIR)/zchg_frame.c \
            $(SRCDIR)/zchg_lattice.c \
            $(SRCDIR)/zchg_store.c \
            $(SRCDIR)/hdgl_sql.c

HEADERS   = $(INCDIR)/zchg_core.h \
            $(INCDIR)/hdgl_substrate.h \
            $(INCDIR)/hdgl_phimix.h \
            $(INCDIR)/hdgl_sql.h \
            $(INCDIR)/zchg_lattice.h \
            $(INCDIR)/zchg_store.h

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

.PHONY: all shared test test-sql test-seal asm test-asm test-asm-sql test-asm-prep sqlite3 test-sqlite3-py test-sqlite3-c bench-asm bench-sign metal-extract shell resign bench-sql bench bench-sqlite migrate migrate-back clean help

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
# v0.3: SQL shell, SQL tests, v0.2 -> v0.3 re-sign tool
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
	        $(SHELL_BIN) $(RESIGN_BIN) test_sql test_sqlite3_real test_sqlite3_hdgl bench_sql bench_sign bench_asm test_asm test_asm_sql test_asm_prep hdgl_metal_extract $(SQLITE3_DIR)
	@echo "Cleaned"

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
	@echo "  make resign        Build hdgl_resign (carry a v0.2 store to v0.3 signing)"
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
