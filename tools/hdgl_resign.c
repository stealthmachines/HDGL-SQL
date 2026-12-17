/*
 * hdgl_resign.c  —  carry an older store over to v0.4 signing
 *
 *   hdgl_resign OLD_DIR NEW_DIR NEW_SECRET
 *
 * Two kinds of older store come in here:
 *   - v0.1/v0.2 stores: every frame carries its own HMAC-SHA256 signature
 *     (OpenSSL). v0.4 has no SHA-256 in it, so it cannot check them.
 *   - v0.3-branch stores (the one-seal build): compact frames under one seal
 *     kept in seal.hdgl. That seal was built on a Mersenne-prime mix that
 *     v0.4 no longer contains, so it cannot check that seal either.
 * This tool copies every store frame from each strand file in OLD_DIR to the
 * same file name in NEW_DIR and signs each one again with NEW_SECRET (the
 * phi-mix). The first open of NEW_DIR with that secret checks those frames
 * once and signs them as statement 1. seal.hdgl / signs.hdgl are not copied.
 *
 * Plainly: the old frames are TRUSTED as they are, not verified. Run it only
 * on a store you know is yours and intact. OLD_DIR is never written to.
 * v0.3 frames keep their stored key, so SQL UPDATE/DELETE work on them.
 * v0.2 frames have no stored key: SELECT works, UPDATE/DELETE through SQL
 * need the key, so re-put those rows with zchg_store_put() if needed.
 */
#define _POSIX_C_SOURCE 200809L

#include "zchg_core.h"
#include "zchg_store.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "hdgl_port.h"

/* the v0.3 compact frame header (version byte 4, no signature field) */
typedef struct __attribute__((packed)) {
    uint8_t  version, type;
    uint32_t reserved;
    uint32_t addr_lo, addr_hi;
    uint32_t payload_len;
    uint64_t timestamp;
} compact_hdr_t;
#define COMPACT_VER 4

static uint8_t *read_all(const char *path, size_t *len) {
    FILE *in = fopen(path, "rb");
    if (!in) { fprintf(stderr, "cannot read %s: %s\n", path, strerror(errno)); return NULL; }
    size_t cap = 65536, n = 0;
    uint8_t *b = malloc(cap);
    while (b) {
        size_t got = fread(b + n, 1, cap - n, in);
        n += got;
        if (n < cap) break;
        uint8_t *nb = realloc(b, cap * 2);
        if (!nb) { free(b); b = NULL; break; }
        b = nb; cap *= 2;
    }
    fclose(in);
    *len = n;
    return b;
}

static int copy_strand(const char *in_path, const char *out_path, uint32_t strand,
                       const char *secret, size_t slen,
                       unsigned long *frames, unsigned long *skipped) {
    size_t len = 0;
    uint8_t *buf = read_all(in_path, &len);
    if (!buf) return -1;
    FILE *out = fopen(out_path, "wb");
    if (!out) { fprintf(stderr, "cannot write %s: %s\n", out_path, strerror(errno)); free(buf); return -1; }
    size_t o = 0;
    int rc = 0;
    while (o < len) {
        zchg_frame_t f; memset(&f, 0, sizeof f);
        size_t hl;
        if (buf[o] == COMPACT_VER) {                       /* v0.3 one-seal frame */
            compact_hdr_t h;
            if (len - o < sizeof h) { (*skipped)++; break; }
            memcpy(&h, buf + o, sizeof h);
            hl = sizeof h;
            if (h.payload_len > zchg_FRAME_MAX_PAYLOAD || len - o - hl < h.payload_len) { (*skipped)++; break; }
            f.header.version = zchg_FRAME_VERSION;
            f.header.type = h.type;
            f.header.strand_id = strand;
            f.header.reserved = h.reserved;
            f.header.authority_ep = h.addr_lo;
            f.header.source_ip = h.addr_hi;
            f.header.payload_len = h.payload_len;
            f.header.timestamp = h.timestamp;
        } else {                                            /* v0.1/v0.2 signed frame */
            if (len - o < sizeof f.header) { (*skipped)++; break; }
            memcpy(&f.header, buf + o, sizeof f.header);
            hl = sizeof f.header;
            if (f.header.payload_len > zchg_FRAME_MAX_PAYLOAD || len - o - hl < f.header.payload_len) { (*skipped)++; break; }
        }
        uint32_t pl = f.header.payload_len;
        const uint8_t *p = buf + o + hl;
        o += hl + pl;
        if (f.header.version != zchg_FRAME_VERSION || f.header.type != ZCHG_FRAME_STORE || pl == 0) {
            (*skipped)++; continue;
        }
        f.payload = (uint8_t *)p; f.payload_len = pl;
        memset(f.header.hmac, 0, sizeof f.header.hmac);
        zchg_hmac_sign_frame(&f, secret, slen);
        if (fwrite(&f.header, sizeof f.header, 1, out) != 1 || fwrite(p, pl, 1, out) != 1) { rc = -1; break; }
        (*frames)++;
    }
    free(buf);
    if (fclose(out) != 0) rc = -1;
    return rc;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: hdgl_resign OLD_DIR NEW_DIR NEW_SECRET\n"
                        "  copies a v0.2 or v0.3-branch store and signs every frame again with the phi-mix.\n"
                        "  old signatures / the old seal are NOT checked; use on stores you trust.\n");
        return 2;
    }
    const char *src = argv[1], *dst = argv[2], *secret = argv[3];
    if (!strcmp(src, dst)) { fprintf(stderr, "OLD_DIR and NEW_DIR must differ\n"); return 2; }
    mkdir(dst, 0755);
    DIR *d = opendir(src);
    if (!d) { fprintf(stderr, "cannot open %s: %s\n", src, strerror(errno)); return 1; }
    unsigned long frames = 0, skipped = 0; int files = 0, rc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (strncmp(e->d_name, "strand_", 7) || n < 5 || strcmp(e->d_name + n - 5, ".hdgl")) continue;
        char ip[4096], op[4096];
        snprintf(ip, sizeof ip, "%s/%s", src, e->d_name);
        snprintf(op, sizeof op, "%s/%s", dst, e->d_name);
        uint32_t strand = (uint32_t)strtoul(e->d_name + 7, NULL, 10);
        if (copy_strand(ip, op, strand, secret, strlen(secret), &frames, &skipped)) rc = 1;
        files++;
    }
    closedir(d);
    printf("re-signed %lu frames in %d strand files (%lu skipped) -> %s\n", frames, files, skipped, dst);
    return rc;
}
