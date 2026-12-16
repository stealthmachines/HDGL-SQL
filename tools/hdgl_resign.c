/*
 * hdgl_resign.c  —  carry a v0.1/v0.2 store over to v0.3 signing
 *
 *   hdgl_resign OLD_DIR NEW_DIR NEW_SECRET
 *
 * v0.2 signed frames with HMAC-SHA256 (OpenSSL). v0.3 signs with the HDGL
 * phi-mix and has no SHA-256 in it, so it cannot check the old signatures.
 * This tool copies every store frame from each strand file in OLD_DIR to
 * the same file name in NEW_DIR and signs it again with NEW_SECRET.
 *
 * Plainly: the old frames are TRUSTED as they are, not verified. Run it only
 * on a store you know is yours and intact. OLD_DIR is never written to.
 * Frames keep their v0.2 payload (no stored key); they read fine in v0.3,
 * and SELECT works on them, but UPDATE/DELETE through SQL need the key, so
 * re-put those rows with zchg_store_put() if you want SQL to change them.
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

static int copy_strand(const char *in_path, const char *out_path, const char *secret, size_t slen,
                       unsigned long *frames, unsigned long *skipped) {
    FILE *in = fopen(in_path, "rb");
    if (!in) { fprintf(stderr, "cannot read %s: %s\n", in_path, strerror(errno)); return -1; }
    FILE *out = fopen(out_path, "wb");
    if (!out) { fprintf(stderr, "cannot write %s: %s\n", out_path, strerror(errno)); fclose(in); return -1; }
    zchg_frame_header_t hdr;
    while (fread(&hdr, sizeof hdr, 1, in) == 1) {
        if (hdr.payload_len > zchg_FRAME_MAX_PAYLOAD) { (*skipped)++; break; }   /* torn tail */
        uint8_t *p = malloc(hdr.payload_len ? hdr.payload_len : 1);
        if (!p) { fclose(in); fclose(out); return -1; }
        if (hdr.payload_len && fread(p, hdr.payload_len, 1, in) != 1) { free(p); (*skipped)++; break; }
        if (hdr.version != zchg_FRAME_VERSION || hdr.type != ZCHG_FRAME_STORE || hdr.payload_len == 0) {
            free(p); (*skipped)++; continue;
        }
        zchg_frame_t f; memset(&f, 0, sizeof f);
        f.header = hdr; f.payload = p; f.payload_len = hdr.payload_len;
        memset(f.header.hmac, 0, sizeof f.header.hmac);
        zchg_hmac_sign_frame(&f, secret, slen);
        if (fwrite(&f.header, sizeof f.header, 1, out) != 1 ||
            fwrite(p, hdr.payload_len, 1, out) != 1) { free(p); fclose(in); fclose(out); return -1; }
        free(p);
        (*frames)++;
    }
    fclose(in);
    if (fclose(out) != 0) return -1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: hdgl_resign OLD_DIR NEW_DIR NEW_SECRET\n"
                        "  copies v0.2 strand files and re-signs every frame with the v0.3 phi-mix.\n"
                        "  old signatures are NOT checked (v0.3 has no SHA-256); use on stores you trust.\n");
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
        if (copy_strand(ip, op, secret, strlen(secret), &frames, &skipped)) rc = 1;
        files++;
    }
    closedir(d);
    printf("re-signed %lu frames in %d strand files (%lu skipped) -> %s\n", frames, files, skipped, dst);
    return rc;
}
