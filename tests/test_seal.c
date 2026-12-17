/* test_seal.c - the one seal of the whole database (v0.3) */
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
static void flip(const char *p, off_t at) {
    int fd = open(p, O_RDWR); unsigned char c;
    if (pread(fd, &c, 1, at) == 1) { c ^= 0x01; if (pwrite(fd, &c, 1, at) != 1) perror("pwrite"); }
    close(fd);
}

int main(void) {
    setenv("HDGL_QUIET", "1", 1);
    zchg_store_t st; char p[512];

    /* 1. write, close, reopen: everything loads, the seal matches */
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

    /* 5. two seal slots: a torn newest seal falls back to the one before it */
    char sp[512]; snprintf(sp, sizeof sp, "%s/seal.hdgl", DIR_);
    size_t slot = 8 + 8 + 4 + 8 * 8 + 20 + 8;
    CHECK(fsize(sp) == (off_t)(2 * slot), "seal file holds two slots");
    unsigned char sl[2][200]; int fd = open(sp, O_RDONLY);
    CHECK(pread(fd, sl, 2 * slot, 0) == (ssize_t)(2 * slot), "read slots"); close(fd);
    /* slot layout: magic(8) gen(8) n(4) lens(8n) sig(20) */
    uint64_t g0, g1; memcpy(&g0, (unsigned char *)sl + 8, 8); memcpy(&g1, (unsigned char *)sl + slot + 8, 8);
    CHECK(g0 + 1 == g1 || g1 + 1 == g0, "slots hold consecutive generations");
    off_t newest = (g1 > g0) ? (off_t)slot : 0;
    /* an altered byte in the last statement's frames: refused, not rolled back */
    {
        int big = biggest_strand(); strand_path(p, sizeof p, big);
        off_t last = fsize(p) - 3;
        flip(p, last);
        CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1 && count_live(&st) == 0, "altered last statement: refused");
        zchg_store_close(&st);
        CHECK(fsize(p) == last + 3, "altered last statement: nothing cut");
        flip(p, last);
    }
    flip(sp, newest + (off_t)slot - 12);                       /* tear the newest seal (its signature bytes) */
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == 1, "torn newest seal: older seal matches");
    CHECK(count_live(&st) == 608, "torn newest seal: only the last statement is lost");
    zchg_store_close(&st);

    /* 6. seal file removed from a sealed store: refused, nothing cut */
    unlink(sp);
    CHECK(open_s(&st, SEC) == 0 && zchg_store_seal_state(&st) == -1 && count_live(&st) == 0, "missing seal: refused");
    zchg_store_close(&st);

    /* 7. a store from before the seal (each frame signed): checked once, then sealed */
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
    snprintf(sp, sizeof sp, "%s/seal.hdgl", DIR_);
    CHECK(fsize(sp) <= 0, "refused store: no seal written");

    /* 9. no secret: no seal, everything loads */
    wipe(DIR_);
    CHECK(zchg_store_open(&st, DIR_, NULL, 0) == 0 && zchg_store_seal_state(&st) == 0, "no secret: no seal");
    put_n(&st, 0, 50); zchg_store_close(&st);
    CHECK(zchg_store_open(&st, DIR_, NULL, 0) == 0 && count_live(&st) == 50, "no secret: reopen");
    zchg_store_close(&st);
    wipe(DIR_);

    printf("%d seal checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
