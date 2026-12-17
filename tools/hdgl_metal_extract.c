/* hdgl_metal_extract.c - copy the HDGL-SQL store out of an hdgl_router64 disk
 * image (or the disk itself) into a directory the C build opens.
 *
 *   ./hdgl_metal_extract bin/hdgl_router64.img ./from_metal
 *   ./hdglsql -key SECRET ./from_metal
 *
 * Disk layout written by asm/hdgl_store.asm (metal build), 512-byte sectors:
 *   LBA 4096              seal.hdgl (both slots)
 *   LBA 4104 + s * 8192   strand s, 4 MiB each, 8 strands
 * Only the bytes the newest seal covers are copied; the C build then checks
 * the seal exactly as it does for its own files. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define NSTR 8
#define SEAL_LBA 4096ULL
#define STRAND_LBA(s) (4096ULL + 8 + (uint64_t)(s) * 8192ULL)
#define SLOT (48 + 8 * NSTR)

static const char *NAMES[NSTR] = { "strand_0_point", "strand_1_line", "strand_2_triangle", "strand_3_tetrahedron",
                                   "strand_4_pentachoron", "strand_5_hexacross", "strand_6_heptacube", "strand_7_octacube" };

static uint64_t le64(const unsigned char *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s IMAGE DIR\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    unsigned char seal[2 * SLOT];
    if (fseek(f, (long)(SEAL_LBA * 512), SEEK_SET) || fread(seal, 1, sizeof seal, f) != sizeof seal) { fprintf(stderr, "no seal sectors\n"); return 1; }
    int best = -1; uint64_t gen = 0;
    for (int k = 0; k < 2; k++) {
        const unsigned char *s = seal + k * SLOT;
        if (memcmp(s, "HDGLSEAL", 8)) continue;
        uint64_t g = le64(s + 8);
        if (best < 0 || g > gen) { best = k; gen = g; }
    }
    if (best < 0) { fprintf(stderr, "no seal on this disk\n"); return 1; }
    mkdir(argv[2], 0755);
    char path[4096];
    snprintf(path, sizeof path, "%s/seal.hdgl", argv[2]);
    FILE *o = fopen(path, "wb");
    if (!o || fwrite(seal, 1, sizeof seal, o) != sizeof seal) { perror(path); return 1; }
    fclose(o);
    printf("seal generation %llu\n", (unsigned long long)gen);
    for (int s = 0; s < NSTR; s++) {
        uint64_t len = le64(seal + best * SLOT + 20 + 8 * s);
        if (len > 8192ULL * 512) { fprintf(stderr, "strand %d: length %llu is past its 4 MiB\n", s, (unsigned long long)len); return 1; }
        char *buf = malloc(len ? len : 1);
        if (!buf) return 1;
        if (fseek(f, (long)(STRAND_LBA(s) * 512), SEEK_SET) || fread(buf, 1, len, f) != len) { fprintf(stderr, "strand %d: short read\n", s); return 1; }
        snprintf(path, sizeof path, "%s/%s.hdgl", argv[2], NAMES[s]);
        o = fopen(path, "wb");
        if (!o || fwrite(buf, 1, len, o) != len) { perror(path); return 1; }
        fclose(o); free(buf);
        printf("  %s.hdgl  %llu bytes\n", NAMES[s], (unsigned long long)len);
    }
    fclose(f);
    return 0;
}
