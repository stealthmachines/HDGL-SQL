/*
 * hdglsql.c  —  interactive shell for HDGL-SQL v0.6 (feels like sqlite3)
 *
 *   hdglsql [-key SECRET] [-strands N] DIR ["SQL; SQL; ..."]
 *
 * The signing secret comes from -key or the HDGL_SECRET environment
 * variable. With neither, frames are written and read unsigned.
 * Plain C, no readline, no third-party code.
 */
#define _POSIX_C_SOURCE 200809L

#include "hdgl_sql.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#if defined(_WIN32)
# include "hdgl_port.h"
# define isatty _isatty
# define setenv(n, v, o) (getenv(n) && !(o) ? 0 : _putenv_s((n), (v)))
#else
# include <unistd.h>
#endif

enum { MODE_LIST, MODE_COLUMN, MODE_BOX, MODE_JSON, MODE_CSV, MODE_LINE };

typedef struct {
    int mode, headers, timer;
    /* buffered rows for column/box/json */
    char ***rows; int nrows, rcap;
    char **names; int ncol;
    int printed_header;
    long long count;
} shell;

static char *dupn(const char *s) { if (!s) return NULL; size_t n = strlen(s); char *p = malloc(n + 1); if (p) memcpy(p, s, n + 1); return p; }

static int utf8_width(const char *s) { int w = 0; for (; s && *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) w++; return w; }

static int row_cb(void *u, int n, char **v, char **names) {
    shell *sh = u;
    sh->count++;
    if (sh->mode == MODE_LIST || sh->mode == MODE_CSV) {
        const char *sep = sh->mode == MODE_CSV ? "," : "|";
        if (sh->headers && !sh->printed_header) {
            for (int i = 0; i < n; i++) printf("%s%s", i ? sep : "", names[i]);
            printf("\n"); sh->printed_header = 1;
        }
        for (int i = 0; i < n; i++) {
            const char *x = v[i] ? v[i] : "";
            if (sh->mode == MODE_CSV && strpbrk(x, ",\"\n")) {
                putchar(i ? ',' : '"'); if (i) putchar('"');
                for (const char *c = x; *c; c++) { if (*c == '"') putchar('"'); putchar(*c); }
                putchar('"');
            } else printf("%s%s", i ? sep : "", x);
        }
        printf("\n");
        return 0;
    }
    if (sh->mode == MODE_LINE) {
        int w = 0;
        for (int i = 0; i < n; i++) if ((int)strlen(names[i]) > w) w = (int)strlen(names[i]);
        if (sh->count > 1) printf("\n");
        for (int i = 0; i < n; i++) printf("%*s = %s\n", w, names[i], v[i] ? v[i] : "");
        return 0;
    }
    if (!sh->names) {
        sh->ncol = n;
        sh->names = malloc(sizeof(char *) * (size_t)(n ? n : 1));
        for (int i = 0; i < n; i++) sh->names[i] = dupn(names[i]);
    }
    if (sh->nrows == sh->rcap) { sh->rcap = sh->rcap ? sh->rcap * 2 : 64; sh->rows = realloc(sh->rows, sizeof(char **) * (size_t)sh->rcap); }
    char **r = malloc(sizeof(char *) * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++) r[i] = dupn(v[i]);
    sh->rows[sh->nrows++] = r;
    return 0;
}

static void json_str(const char *s) {
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { putchar('\\'); putchar(*s); }
        else if (*s == '\n') printf("\\n");
        else if ((unsigned char)*s < 0x20) printf("\\u%04x", *s);
        else putchar(*s);
    }
    putchar('"');
}
static int looks_num(const char *s) {
    if (!s || !*s) return 0;
    char *e; strtod(s, &e);
    return *e == '\0' && strcmp(s, "Inf") && strcmp(s, "-Inf") && strcmp(s, "NaN");
}

static void flush_rows(shell *sh) {
    if (sh->mode == MODE_JSON) {
        if (sh->nrows) {
            printf("[");
            for (int r = 0; r < sh->nrows; r++) {
                printf(r ? ",\n{" : "{");
                for (int i = 0; i < sh->ncol; i++) {
                    if (i) putchar(',');
                    json_str(sh->names[i]); putchar(':');
                    const char *x = sh->rows[r][i];
                    if (!x) printf("null"); else if (looks_num(x)) printf("%s", x); else json_str(x);
                }
                printf("}");
            }
            printf("]\n");
        }
    } else if (sh->mode == MODE_COLUMN || sh->mode == MODE_BOX) {
        if (sh->nrows) {
            int *w = calloc((size_t)sh->ncol, sizeof(int));
            for (int i = 0; i < sh->ncol; i++) w[i] = utf8_width(sh->names[i]);
            for (int r = 0; r < sh->nrows; r++) for (int i = 0; i < sh->ncol; i++) {
                int k = utf8_width(sh->rows[r][i] ? sh->rows[r][i] : "");
                if (k > w[i]) w[i] = k;
            }
            int box = sh->mode == MODE_BOX;
            #define LINE(l, m, rr) do { if (box) { printf("%s", l); for (int i = 0; i < sh->ncol; i++) { for (int k = 0; k < w[i] + 2; k++) printf("─"); printf("%s", i + 1 < sh->ncol ? m : rr); } printf("\n"); } } while (0)
            LINE("┌", "┬", "┐");
            if (box) printf("│");
            for (int i = 0; i < sh->ncol; i++) { int pad = w[i] - utf8_width(sh->names[i]); printf(box ? " %s%*s │" : "%s%*s  ", sh->names[i], pad, ""); }
            printf("\n");
            if (box) LINE("├", "┼", "┤");
            else { for (int i = 0; i < sh->ncol; i++) { for (int k = 0; k < w[i]; k++) putchar('-'); printf("  "); } printf("\n"); }
            for (int r = 0; r < sh->nrows; r++) {
                if (box) printf("│");
                for (int i = 0; i < sh->ncol; i++) {
                    const char *x = sh->rows[r][i] ? sh->rows[r][i] : "";
                    int pad = w[i] - utf8_width(x);
                    if (looks_num(x)) printf(box ? " %*s%s │" : "%*s%s  ", pad, "", x);
                    else printf(box ? " %s%*s │" : "%s%*s  ", x, pad, "");
                }
                printf("\n");
            }
            LINE("└", "┴", "┘");
            free(w);
        }
    }
    for (int r = 0; r < sh->nrows; r++) { for (int i = 0; i < sh->ncol; i++) free(sh->rows[r][i]); free(sh->rows[r]); }
    free(sh->rows); sh->rows = NULL; sh->nrows = sh->rcap = 0;
    if (sh->names) { for (int i = 0; i < sh->ncol; i++) free(sh->names[i]); free(sh->names); sh->names = NULL; }
    sh->printed_header = 0;
}

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }

static int run_sql(hdgl_db *db, shell *sh, const char *sql) {
    char *err = NULL;
    sh->count = 0;
    double t0 = now_s();
    int rc = hdgl_exec(db, sql, row_cb, sh, &err);
    double t1 = now_s();
    flush_rows(sh);
    if (rc != HDGL_OK) { fprintf(stderr, "Error: %s\n", err ? err : "unknown"); hdgl_free(err); }
    if (sh->timer) printf("Run Time: real %.6f s  (%lld rows)\n", t1 - t0, sh->count);
    return rc;
}

/* collect record types for .tables */
typedef struct { char t[64][32]; int n; } typeset;
static void type_cb(zchg_store_record_t *r, void *u) {
    typeset *ts = u;
    if (!strcmp(r->record_type, "__schema")) return;
    for (int i = 0; i < ts->n; i++) if (!strcmp(ts->t[i], r->record_type)) return;
    if (ts->n < 64) snprintf(ts->t[ts->n++], 32, "%s", r->record_type);
}
static int name_cb(void *u, int n, char **v, char **names) {
    (void)n; (void)names;
    typeset *ts = u;
    for (int i = 0; i < ts->n; i++) if (v[0] && !strcmp(ts->t[i], v[0])) return 0;
    if (ts->n < 64 && v[0]) snprintf(ts->t[ts->n++], 32, "%s", v[0]);
    return 0;
}
static int sql_cb(void *u, int n, char **v, char **names) { (void)u; (void)n; (void)names; printf("%s;\n", v[0] ? v[0] : ""); return 0; }

static void help(void) {
    printf(
        ".tables              list tables (declared, plus record types without a schema)\n"
        ".schema [TABLE]      show CREATE TABLE statements\n"
        ".mode MODE           list | column | box | json | csv | line\n"
        ".headers on|off      column names in list/csv mode\n"
        ".timer on|off        time each statement\n"
        ".signals             per-strand authority and counts\n"
        ".read FILE           run SQL from a file\n"
        ".flush               write buffered frames to disk\n"
        ".quit                exit\n"
        "\nExtra columns on every row: rowid _key _phi _parent _strand _authority _ts _type _payload\n"
        "Every version of every row:  SELECT * FROM t HISTORY WHERE id = 1;\n");
}

static int run_file(hdgl_db *db, shell *sh, const char *path);

static int dot(hdgl_db *db, shell *sh, char *line) {
    char *argv[4] = {0}; int argc = 0;
    for (char *p = strtok(line, " \t\r\n"); p && argc < 4; p = strtok(NULL, " \t\r\n")) argv[argc++] = p;
    if (!argc) return 0;
    const char *c = argv[0];
    if (!strcmp(c, ".quit") || !strcmp(c, ".exit")) return 1;
    if (!strcmp(c, ".help")) help();
    else if (!strcmp(c, ".tables")) {
        typeset ts; ts.n = 0;
        hdgl_exec(db, "SELECT name FROM __schema", name_cb, &ts, NULL);
        zchg_store_scan(hdgl_store(db), type_cb, &ts);
        for (int i = 0; i < ts.n; i++) printf("%s%s", i ? "  " : "", ts.t[i]);
        if (ts.n) printf("\n");
    } else if (!strcmp(c, ".schema")) {
        char q[256];
        if (argc > 1) snprintf(q, sizeof q, "SELECT sql FROM __schema WHERE name = '%s'", argv[1]);
        else snprintf(q, sizeof q, "SELECT sql FROM __schema ORDER BY name");
        char *err = NULL;
        if (hdgl_exec(db, q, sql_cb, NULL, &err) != HDGL_OK) { fprintf(stderr, "Error: %s\n", err); hdgl_free(err); }
    } else if (!strcmp(c, ".mode") && argc > 1) {
        static const char *m[] = { "list", "column", "box", "json", "csv", "line", NULL };
        int f = -1;
        for (int i = 0; m[i]; i++) if (!strcmp(argv[1], m[i])) f = i;
        if (f < 0) fprintf(stderr, "Error: mode should be one of: list column box json csv line\n"); else sh->mode = f;
    } else if (!strcmp(c, ".headers") && argc > 1) sh->headers = !strcmp(argv[1], "on");
    else if (!strcmp(c, ".timer") && argc > 1) sh->timer = !strcmp(argv[1], "on");
    else if (!strcmp(c, ".flush")) zchg_store_flush(hdgl_store(db));
    else if (!strcmp(c, ".signals")) {
        zchg_store_t *st = hdgl_store(db);
        zchg_strand_signal_t *sg = calloc(st->strand_count, sizeof *sg);
        uint32_t n = 0;
        zchg_store_strand_signals_n(st, sg, &n);
        printf("strand  name          records   frames   authority\n");
        for (uint32_t i = 0; i < n; i++)
            printf("%6u  %-12s %8llu %8llu   %.3f\n", sg[i].strand_id, sg[i].strand_name,
                   (unsigned long long)sg[i].record_count, (unsigned long long)sg[i].frame_count, sg[i].authority_w);
        free(sg);
    } else if (!strcmp(c, ".read") && argc > 1) run_file(db, sh, argv[1]);
    else fprintf(stderr, "Error: unknown command or invalid arguments: \"%s\". Enter \".help\" for help\n", c + 1);
    return 0;
}

/* statement complete? (a ';' outside quotes and comments at the end) */
static int complete(const char *s) {
    int q = 0; char qc = 0; int last_semi = 0;
    for (const char *p = s; *p; p++) {
        if (q) { if (*p == qc) q = 0; continue; }
        if (*p == '\'' || *p == '"' || *p == '`') { q = 1; qc = *p; last_semi = 0; continue; }
        if (*p == '-' && p[1] == '-') { while (*p && *p != '\n') p++; if (!*p) break; continue; }
        if (*p == ';') last_semi = 1;
        else if (!isspace((unsigned char)*p)) last_semi = 0;
    }
    return last_semi;
}

static int run_stream(hdgl_db *db, shell *sh, FILE *in, int interactive) {
    char line[65536];
    char *buf = NULL; size_t blen = 0;
    for (;;) {
        if (interactive) { printf(blen ? "   ...> " : "hdglsql> "); fflush(stdout); }
        if (!fgets(line, sizeof line, in)) break;
        if (!blen) {
            char *p = line; while (isspace((unsigned char)*p)) p++;
            if (*p == '.') { if (dot(db, sh, p)) { free(buf); return 1; } continue; }
            if (!*p) continue;
        }
        size_t l = strlen(line);
        buf = realloc(buf, blen + l + 1);
        memcpy(buf + blen, line, l + 1); blen += l;
        if (complete(buf)) { run_sql(db, sh, buf); blen = 0; buf[0] = '\0'; }
    }
    if (blen) { char *p = buf; while (isspace((unsigned char)*p)) p++; if (*p) run_sql(db, sh, buf); }
    free(buf);
    return 0;
}
static int run_file(hdgl_db *db, shell *sh, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "Error: cannot open \"%s\"\n", path); return 0; }
    int q = run_stream(db, sh, f, 0);
    fclose(f);
    return q;
}

int main(int argc, char **argv) {
    const char *key = getenv("HDGL_SECRET"), *dir = NULL, *sql = NULL;
    unsigned strands = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-key") && i + 1 < argc) key = argv[++i];
        else if (!strcmp(argv[i], "-strands") && i + 1 < argc) strands = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { dir = NULL; break; }
        else if (!dir) dir = argv[i];
        else sql = argv[i];
    }
    if (!dir) {
        fprintf(stderr, "usage: hdglsql [-key SECRET] [-strands N] DIR [\"SQL\"]\n"
                        "       secret also from $HDGL_SECRET; without one, frames are unsigned\n");
        return 2;
    }
    setenv("HDGL_QUIET", "1", 0);
    hdgl_db *db;
    if (hdgl_open_ex(dir, key, strands, &db) != HDGL_OK) { fprintf(stderr, "Error: cannot open store %s\n", dir); return 1; }
    shell sh; memset(&sh, 0, sizeof sh);
    int interactive = !sql && isatty(0);
    if (interactive) {
        sh.mode = MODE_BOX; sh.headers = 1;
        printf("HDGL-SQL v0.6  store %s  (%u strands%s)\nEnter \".help\" for usage hints.\n", dir,
               hdgl_store(db)->strand_count, key && *key ? ", signed" : ", UNSIGNED: no -key / HDGL_SECRET");
    }
    int rc = 0;
    if (sql) rc = run_sql(db, &sh, sql) == HDGL_OK ? 0 : 1;
    else run_stream(db, &sh, stdin, interactive);
    hdgl_close(db);
    return rc;
}
