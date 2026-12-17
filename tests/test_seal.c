/* test_seal.c - one sign per statement (v0.4) */
#define _POSIX_C_SOURCE 200809L
#include "zchg_core.h"
#include "zchg_store.h"
#include "zchg_lattice.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails = 0, checks = 0;
#define CHECK(c, msg) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); } } while (0)

static const char *SEC = "seal-test-secret";
static const char *DIR_ = "/tmp/hdgl_test_seal";

static void wipe(const char *d) {
    DIR *dd = opendir(d); if (!dd) return;
    struct dirent *e; char p[4096];
    while ((e = readdir(dd))) { if (e->d_name[0] == '.') continue; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    closedir(dd); rmdir(d);
}
static int open_s(zchg_store_t *st, const char *sec) { return zchg_store_open(st, DIR_, sec, strlen(sec)); }
static void put_n(zchg_store_t *st, int from, int to) {
    char k[64], v[128];
    for (int i = from; i < to; i++) {
        snprintf(k, sizeof k, "t/%d", i); snprintf(v, sizeof v, "{\"i\":%d,\"pad\":\"xxxxxxxxxxxxxxxx\"}", i);
        zchg_store_put(st, k, "t", NULL, v, strlen(v));
    }
}
static int count_live(zchg_store_t *st) {
    int n = 0;
    for (uint32_t i = 0; i < st->index_cap; i++) if (st->index[i] && !st->index[i]->deleted) n++;
    return n;
}
static void strand_path(char *out, size_t n, int s) {
    static const char *names[8] = { "point","line","triangle","tetrahedron","pentachoron","hexacross","heptacube","octacube" };
    snprintf(out, n, "%s/strand_%d_%s.hdgl", DIR_, s, names[s]);
}
static off_t fsize(const char *p) { struct stat st; return stat(p, &st) == 0 ? st.st_size : -1; }
static int biggest_strand(void) {
    int best = 0; off_t bs = -1; char p[512];
    for (int s = 0; s < 8; s++) { strand_path(p, sizeof p, s); if (fsize(p) > bs) { bs = fsize(p); best = s; } }
    return best;
}
static unsigned char *slurp(const char *p, size_t *n) {
    FILE *fp = fopen(p, "rb"); if (!fp) { *n = 0; return NULL; }
    fseek(fp, 0, SEEK_END); long l = ftell(fp); fseek(fp, 0, SEEK_SET);
    unsigned char *b = malloc(l ? (size_t)l : 1); *n = fread(b, 1, (size_t)l, fp); fclose(fp); return b;
}
static void spit(const char *p, const unsigned char *b, size_t n) {
    FILE *fp = fopen(p, "wb"); if (n && fwrite(b, 1, n, fp) != n) perror("fwrite"); fclose(fp);
}
static size_t rec_size(const unsigned char *r) { uint32_t k; memcpy(&k, r + 8, 4); return 12 + 20 * (size_t)k + 28; }
static void flip(const char *p, off_t at) {
    int fd = open(p, O_RDWR); unsigned char c;
    if (pread(fd, &c, 1, at) == 1) { c ^= 0x01; if (pwrite(fd, &c, 1, at) != 1) perror("pwrite"); }
    close(fd);
}

int main(void) {
    setenv("HDGL_QUIET", "1", 1);
    setenv("HDGL_VERIFY_ALL", "1", 1);   /* v0.6: these checks are about the full open (test_tier covers snap.hdgl) */
    zchg_store_t st; char p[512];

    /* 1. write, close, reopen: everything loads, every sign matches */
    wipe(DIR_);
    CHECK(open_s(&st, SEC) == 0, "open new");
    CHECK(zchg_store_seal_state(&st) == 1, "new store sealed");
    zchg_store_batch_begin(&st); put_n(&st, 0, 500); zchg_store_batch_end(&st);
    put_n(&st, 500, 600);                                   /* puts outside a batch: each its own statement */
    zchg_store_delete(&st, "t/7");
    zchg_store_close(&st);
    CHECK(open_s(&st, SEC) == 0, "reopen");
    CHECK(zchg_store_seal_state(&st) == 1, "reopen matches");
    CHECK(count_live(&st) == 599, "599 rows after reopen");
    CHECK(zchg_store_get(&st, "t/7") == NULL || zchg_store_get(&st, "t/7")->deleted, "delete kept");
    zchg_store_close(&st);

    /* 2. one flipped byte anywhere: nothing loads, writes refused; flip back: all loads */
    int bs = biggest_strand(); strand_path(p, sizeof p, bs);
    off_t mid = fsize(p) / 2;
    flip(p, mid);
    CHECK(open_s(&st, SEC) == 0, "open altered");
    CHECK(zchg_store_seal_state(&st) == -1, "altered byte rejected");
    CHECK(count_live(&st) == 0, "altered: nothing loaded");
    CHECK(zchg_store_put(&st, "t/x", "t", NULL, "{}", 2) == ZCHG_ERR_SEAL, "altered: write refused");
    zchg_store_close(&st);
    CHECK(fsize(p) > mid, "altered store left as it was");
    flip(p, mid);
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1 && count_live(&st) == 599, "flipped back: all loads");
    zchg_store_close(&st);

    /* 3. wrong secret: nothing */
    CHECK(open_s(&st, "not-the-secret") == 0, "open wrong secret");
    CHECK(zchg_store_seal_state(&st) == -1 && count_live(&st) == 0, "wrong secret: nothing loaded");
    zchg_store_close(&st);

    /* 4. a crash in the middle of a statement: the statement is gone, the rest stays */
    off_t before[8];
    for (int s = 0; s < 8; s++) { strand_path(p, sizeof p, s); before[s] = fsize(p); }
    pid_t pid = fork();
    if (pid == 0) {
        zchg_store_t c; open_s(&c, SEC);
        zchg_store_batch_begin(&c); put_n(&c, 10000, 40000);     /* > 256 KiB a strand: written early, unsealed */
        _exit(0);                                                /* no batch end, no close */
    }
    int wst; waitpid(pid, &wst, 0);
    off_t grown = 0;
    for (int s = 0; s < 8; s++) { strand_path(p, sizeof p, s); grown += fsize(p) - before[s]; }
    CHECK(grown > 0, "crashed statement left bytes on disk");
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1, "after crash: seal matches");
    CHECK(count_live(&st) == 599, "after crash: unfinished statement cut off");
    int same = 1;
    for (int s = 0; s < 8; s++) { strand_path(p, sizeof p, s); if (fsize(p) != before[s]) same = 0; }
    CHECK(same, "after crash: strands cut back to the sealed length");
    put_n(&st, 600, 610);
    zchg_store_close(&st);
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1 && count_live(&st) == 609, "writes after crash recovery");
    zchg_store_close(&st);

    /* 5. the sign log: one record per statement, chained */
    char sp[512]; snprintf(sp, sizeof sp, "%s/signs.hdgl", DIR_);
    {
        size_t fl; unsigned char *f = slurp(sp, &fl);
        int nrec = 0; size_t off = 16, offs[2048];
        CHECK(f && fl > 16 && memcmp(f, "HDGLSIGN", 8) == 0, "sign log header");
        while (f && off + 12 <= fl && nrec < 2048) { offs[nrec++] = off; off += rec_size(f + off); }
        CHECK(off == fl, "sign log is whole records");
        /* statements so far: 1 batch + 100 puts + 1 delete + 10 puts = 112 */
        CHECK(nrec == 112, "one record per statement");
        uint64_t s1, sl; memcpy(&s1, f + offs[0], 8); memcpy(&sl, f + offs[nrec - 1], 8);
        CHECK(s1 == 1 && sl == 112, "records numbered 1..112");
        /* swap two records of the same size: refused */
        size_t a = offs[50], b = offs[51], rs = rec_size(f + a);
        if (rec_size(f + b) == rs) {
            unsigned char *g = malloc(fl); memcpy(g, f, fl);
            memcpy(g + a, f + b, rs); memcpy(g + b, f + a, rs);
            spit(sp, g, fl);
            CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1 && count_live(&st) == 0, "reordered records: refused");
            zchg_store_close(&st); free(g);
        } else CHECK(0, "records 51 and 52 differ in size");
        /* drop a middle record: refused */
        {
            unsigned char *g = malloc(fl); size_t r0 = offs[60], r1 = offs[61];
            memcpy(g, f, r0); memcpy(g + r0, f + r1, fl - r1);
            spit(sp, g, fl - (r1 - r0));
            CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1, "dropped record: refused");
            zchg_store_close(&st); free(g);
        }
        /* a record twice: refused */
        {
            size_t r0 = offs[70], r1 = offs[71];
            unsigned char *g = malloc(fl + (r1 - r0));
            memcpy(g, f, r1); memcpy(g + r1, f + r0, r1 - r0); memcpy(g + r1 + (r1 - r0), f + r1, fl - r1);
            spit(sp, g, fl + (r1 - r0));
            CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1, "duplicated record: refused");
            zchg_store_close(&st); free(g);
        }
        /* an altered byte in the last statement's frames: refused, nothing cut */
        spit(sp, f, fl);
        {
            int big = biggest_strand(); strand_path(p, sizeof p, big);
            off_t last = fsize(p) - 3;
            flip(p, last);
            CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1 && count_live(&st) == 0, "altered last statement: refused");
            zchg_store_close(&st);
            CHECK(fsize(p) == last + 3, "altered last statement: nothing cut");
            flip(p, last);
        }
        /* a torn last record: that statement is lost, the rest loads */
        spit(sp, f, fl - 5);
        CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1, "torn last record: the rest matches");
        CHECK(count_live(&st) == 608, "torn last record: only the last statement is lost");
        zchg_store_close(&st);
        CHECK(fsize(sp) == (off_t)offs[nrec - 1], "torn record cut off");
        /* rolled back by cutting whole records: loads the older state (not detected, as with any MAC chain) */
        free(f);
    }

    /* 6. sign log removed from a signed store: refused, nothing cut */
    off_t keep = fsize(p);
    unlink(sp);
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1 && count_live(&st) == 0, "missing sign log: refused");
    zchg_store_close(&st);
    CHECK(fsize(p) == keep, "missing sign log: nothing cut");

    /* 6b. a crash in the first statement of a new store: cut off, store empty */
    wipe(DIR_);
    pid = fork();
    if (pid == 0) {
        zchg_store_t c; open_s(&c, SEC);
        zchg_store_batch_begin(&c); put_n(&c, 0, 30000);
        _exit(0);
    }
    waitpid(pid, &wst, 0);
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1 && count_live(&st) == 0, "crashed first statement: cut off");
    put_n(&st, 0, 5); zchg_store_close(&st);
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1 && count_live(&st) == 5, "writes after a crashed first statement");
    zchg_store_close(&st);

    /* 6c. every bit of a small store, flipped one at a time: never loads altered data */
    wipe(DIR_);
    open_s(&st, SEC);
    for (int i = 0; i < 6; i++) { zchg_store_batch_begin(&st); put_n(&st, 3 * i, 3 * i + 3); zchg_store_batch_end(&st); }
    zchg_store_close(&st);
    {
        int ok = 1, tried = 0, rolled = 0;
        char fpath[9][512]; unsigned char *orig[9]; size_t olen[9];
        for (int fi = 0; fi <= 8; fi++) {
            if (fi < 8) strand_path(fpath[fi], sizeof fpath[fi], fi); else snprintf(fpath[fi], sizeof fpath[fi], "%s", sp);
            orig[fi] = slurp(fpath[fi], &olen[fi]);
        }
        for (int fi = 0; fi <= 8; fi++) {
            for (size_t at = 0; at < olen[fi]; at++) for (int bit = 0; bit < 8; bit++) {
                unsigned char *g = malloc(olen[fi]); memcpy(g, orig[fi], olen[fi]); g[at] ^= (unsigned char)(1 << bit);
                spit(fpath[fi], g, olen[fi]); free(g); tried++;
                zchg_store_t q; open_s(&q, SEC);
                int sst = zchg_store_seal_state(&q), live = count_live(&q);
                /* allowed: refused, or (sign log only) whole trailing statements cut off */
                if (sst == 1) { if (fi < 8 || live % 3 != 0 || live >= 18) ok = 0; else rolled++; }
                zchg_store_close(&q);
                for (int r = 0; r <= 8; r++) spit(fpath[r], orig[r], olen[r]);
            }
        }
        for (int fi = 0; fi <= 8; fi++) free(orig[fi]);
        printf("bit flips: %d tried, %d rolled back whole statements (flips in the last record), rest refused\n", tried, rolled);
        CHECK(ok, "every flipped bit refused or cut whole statements");
    }

    /* 7. a store from before the seal (each frame signed): checked once, then signed */
    wipe(DIR_); mkdir(DIR_, 0755);
    for (int i = 0; i < 300; i++) {
        char k[32], v[64]; snprintf(k, sizeof k, "old/%d", i); snprintf(v, sizeof v, "{\"i\":%d}", i);
        uint64_t phi = zchg_compute_phi_tau(k, strlen(k));
        int s = (int)(phi & 7);
        uint8_t enc[256]; size_t o = 0;
        enc[o++] = 0x80 | 1; enc[o++] = 't'; enc[o++] = 0;
        enc[o++] = (uint8_t)strlen(k); enc[o++] = 0; memcpy(enc + o, k, strlen(k)); o += strlen(k);
        memcpy(enc + o, v, strlen(v)); o += strlen(v);
        zchg_frame_t f; memset(&f, 0, sizeof f);
        f.header.version = zchg_FRAME_VERSION; f.header.type = ZCHG_FRAME_STORE; f.header.strand_id = (uint32_t)s;
        f.header.reserved = 256; f.header.authority_ep = (uint32_t)phi; f.header.source_ip = (uint32_t)(phi >> 32);
        f.header.payload_len = (uint32_t)o; f.header.timestamp = 1; f.payload = enc; f.payload_len = o;
        zchg_hmac_sign_frame(&f, SEC, strlen(SEC));
        strand_path(p, sizeof p, s);
        int sfd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (write(sfd, &f.header, sizeof f.header) < 0 || write(sfd, enc, o) < 0) perror("write");
        close(sfd);
    }
    for (int s = 0; s < 8; s++) { strand_path(p, sizeof p, s); close(open(p, O_WRONLY | O_CREAT, 0644)); }
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1, "old store adopted");
    CHECK(count_live(&st) == 300, "old store: all 300 rows");
    put_n(&st, 0, 10);                                         /* new compact frames after old ones */
    zchg_store_close(&st);
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1 && count_live(&st) == 310, "old + new frames reopen");
    zchg_store_close(&st);

    /* 8. an old store with one bad frame is not adopted */
    wipe(DIR_); mkdir(DIR_, 0755);
    {
        char k[] = "old/1", v[] = "{}";
        uint64_t phi = zchg_compute_phi_tau(k, strlen(k));
        uint8_t enc[64]; size_t o = 0;
        enc[o++] = 0x81; enc[o++] = 't'; enc[o++] = 0; enc[o++] = 5; enc[o++] = 0;
        memcpy(enc + o, k, 5); o += 5; memcpy(enc + o, v, 2); o += 2;
        zchg_frame_t f; memset(&f, 0, sizeof f);
        f.header.version = zchg_FRAME_VERSION; f.header.type = ZCHG_FRAME_STORE;
        f.header.authority_ep = (uint32_t)phi; f.header.source_ip = (uint32_t)(phi >> 32);
        f.header.payload_len = (uint32_t)o; f.payload = enc; f.payload_len = o;
        zchg_hmac_sign_frame(&f, "some-other-secret", 17);
        strand_path(p, sizeof p, (int)(phi & 7));
        int sfd = open(p, O_WRONLY | O_CREAT, 0644);
        if (write(sfd, &f.header, sizeof f.header) < 0 || write(sfd, enc, o) < 0) perror("write");
        close(sfd);
    }
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1 && count_live(&st) == 0, "old store with a bad frame refused");
    zchg_store_close(&st);
    CHECK(fsize(sp) <= 0, "refused store: no sign written");

    /* 9. no secret: no seal, everything loads */
    wipe(DIR_);
    CHECK(zchg_store_open(&st, DIR_, NULL, 0) == 0 && zchg_store_seal_state(&st) == 0, "no secret: no seal");
    put_n(&st, 0, 50); zchg_store_close(&st);
    CHECK(zchg_store_open(&st, DIR_, NULL, 0) == 0 && count_live(&st) == 50, "no secret: reopen");
    zchg_store_close(&st);
    wipe(DIR_);

    /* the ladder alone is linear: +d, -d, -d on three words in a row would
     * leave its pair unchanged. The fold must catch every such keyless edit. */
    {
        int same = 0;
        for (int t = 0; t < 200000; t++) {
            uint8_t m[32], m2[32], o[20], o2[20]; uint32_t w, d = 1 + (uint32_t)(t % 4096);
            for (int i = 0; i < 32; i++) m[i] = (uint8_t)(t * 7 + i * 13);
            memcpy(m2, m, 32);
            memcpy(&w, m2 + 12, 4); w += d; memcpy(m2 + 12, &w, 4);
            memcpy(&w, m2 + 16, 4); w -= d; memcpy(m2 + 16, &w, 4);
            memcpy(&w, m2 + 20, 4); w -= d; memcpy(m2 + 20, &w, 4);
            zchg_sign_statement(SEC, strlen(SEC), m, 32, o); zchg_sign_statement(SEC, strlen(SEC), m2, 32, o2);
            if (!memcmp(o, o2, 20)) same++;
        }
        CHECK(same == 0, "keyless +d,-d,-d word edits: every one changes the sign");
        fprintf(stderr, "keyless +d,-d,-d edits: 200000 tried, %d kept the sign\n", same);
    }
    printf("%d seal checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
