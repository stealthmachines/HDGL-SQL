/* hdgl_metal_extract.c - copy the HDGL-SQL store out of an hdgl_router64 disk
 * image (or the disk itself) into a directory the C build opens.
 *
 *   ./hdgl_metal_extract bin/hdgl_router64.img ./from_metal
 *   ./hdglsql -key SECRET ./from_metal
 *
 * Disk layout written by asm/hdgl_store.asm (metal build), 512-byte sectors:
 *   LBA 4096              the sign log's length: "HDGLSLOG", u64
 *   LBA 4104 + s * 8192   strand s, 4 MiB each, 8 strands
 *   LBA 69640             signs.hdgl (4 MiB): one record per statement
 * The sign log is copied as far as its length says, and each strand as far
 * as the records name; the C build then checks every statement's sign
 * exactly as it does for its own files. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define NSTR 8
#define LEN_LBA 4096ULL
#define STRAND_LBA(s) (4096ULL + 8 + (uint64_t)(s) * 8192ULL)
#define SLOG_LBA (4096ULL + 8 + NSTR * 8192ULL)
#define AREA (8192ULL * 512)

static const char *NAMES[NSTR] = { "strand_0_point", "strand_1_line", "strand_2_triangle", "strand_3_tetrahedron",
                                   "strand_4_pentachoron", "strand_5_hexacross", "strand_6_heptacube", "strand_7_octacube" };

static uint64_t le64(const unsigned char *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint32_t le32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s IMAGE DIR\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    unsigned char hd[16];
    if (fseek(f, (long)(LEN_LBA * 512), SEEK_SET) || fread(hd, 1, 16, f) != 16) { fprintf(stderr, "no sign-log sector\n"); return 1; }
    if (memcmp(hd, "HDGLSLOG", 8)) { fprintf(stderr, "no sign log on this disk (a store from before the signs is not read by this tool)\n"); return 1; }
    uint64_t fl = le64(hd + 8);
    if (fl > AREA) { fprintf(stderr, "sign log length %llu is past its 4 MiB\n", (unsigned long long)fl); return 1; }
    unsigned char *log = malloc(fl ? fl : 1);
    if (!log || fseek(f, (long)(SLOG_LBA * 512), SEEK_SET) || fread(log, 1, fl, f) != fl) { fprintf(stderr, "sign log: short read\n"); return 1; }
    /* the most bytes each strand's records name */
    uint64_t end[NSTR] = { 0 }, nrec = 0;
    for (uint64_t off = 16; fl >= 16 && off + 12 <= fl; nrec++) {
        uint32_t k = le32(log + off + 8);
        if (k == 0 || k > NSTR || off + 12 + 20ULL * k + 40 > fl) break;
        for (uint32_t i = 0; i < k; i++) {
            const unsigned char *e = log + off + 12 + 20 * i;
            uint32_t s = le32(e);
            uint64_t x = le64(e + 4) + le64(e + 12);
            if (s < NSTR && x > end[s]) end[s] = x;
        }
        off += 12 + 20ULL * k + 40;
    }
    mkdir(argv[2], 0755);
    char path[4096];
    snprintf(path, sizeof path, "%s/signs.hdgl", argv[2]);
    FILE *o = fopen(path, "wb");
    if (!o || (fl && fwrite(log, 1, fl, o) != fl)) { perror(path); return 1; }
    fclose(o);
    printf("signs.hdgl  %llu bytes, %llu statements\n", (unsigned long long)fl, (unsigned long long)nrec);
    for (int s = 0; s < NSTR; s++) {
        uint64_t len = end[s];
        if (len > AREA) { fprintf(stderr, "strand %d: length %llu is past its 4 MiB\n", s, (unsigned long long)len); return 1; }
        char *buf = malloc(len ? len : 1);
        if (!buf) return 1;
        if (fseek(f, (long)(STRAND_LBA(s) * 512), SEEK_SET) || fread(buf, 1, len, f) != len) { fprintf(stderr, "strand %d: short read\n", s); return 1; }
        snprintf(path, sizeof path, "%s/%s.hdgl", argv[2], NAMES[s]);
        o = fopen(path, "wb");
        if (!o || (len && fwrite(buf, 1, len, o) != len)) { perror(path); return 1; }
        fclose(o); free(buf);
        printf("  %s.hdgl  %llu bytes\n", NAMES[s], (unsigned long long)len);
    }
    free(log);
    fclose(f);
    return 0;
}
