/*
 * zchg_store.c  —  HDGL-sql v0.2: Strand-Native Persistent Store
 *
 * v0.2 scaling additions over v0.1:
 *   • Arbitrary strand count (power of 2, 8–256) — finer key distribution
 *   • Dynamic/growable in-memory index — no 4096-slot cap; auto-rehashes
 *   • Shard-aware routing — multi-node key space partitioning
 *   • Per-store write buffers — multiple store instances are independent
 *
 * On-disk format is identical to v0.1 (backward-compatible).
 */

#define _POSIX_C_SOURCE 200809L

#include "zchg_store.h"
#include "zchg_lattice.h"
#include "hdgl_phimix.h"
#include <stddef.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

int zchg_store_quiet = 0;   /* 1: no boot summary (libraries set it) */

/* ============================================================================
 * Per-strand coalescing write buffer (internal to this translation unit)
 * ============================================================================
 * Frames are packed here until WBUF_FLUSH_COUNT is reached or
 * zchg_store_flush() is called.  In v0.2 this is heap-allocated per-store
 * (stored in store->_wbuf) rather than a static global, so multiple store
 * instances in the same process are fully independent.
 * Raise WBUF_FLUSH_COUNT to e.g. 16 to amortise VFS overhead at the cost of
 * a small durability window. */
#define WBUF_FLUSH_COUNT  1
#define WBUF_MAX_BYTES    (65536 * 4)   /* 256 KiB safety cap per strand */

typedef struct {
    uint8_t  *data;
    size_t    len;
    size_t    cap;
    int       count;    /* frames staged */
} _strand_wbuf_t;

/* ----------------------------------------------------------------------------
 * One sign per statement (v0.3). Frames carry no signature of their own:
 * every statement is signed as a whole, over exactly the bytes it wrote,
 * chained to the statement before it (see "one sign per statement" below).
 * Stores from before (one seal for the whole database in seal.hdgl, or a
 * signature on every frame) are checked once on open and signed as one
 * statement if they pass.
 * ------------------------------------------------------------------------- */
#include "hdgl_substrate.h"

#define _SF_VER        4                    /* sealed frame: compact header, no signature field */
typedef struct __attribute__((packed)) {
    uint8_t  version, type;
    uint32_t reserved;                      /* authority (fixed point) */
    uint32_t addr_lo, addr_hi;              /* phi address */
    uint32_t payload_len;
    uint64_t timestamp;
} _sframe_hdr_t;                            /* 26 bytes */

typedef struct {
    hdgl_sub_t u;                           /* the running chain */
    uint8_t    part[4];                     /* bytes of an unfinished word */
    uint32_t   np;
    uint64_t   len;                         /* bytes taken in */
} _chain_t;

#define _SEAL_MAGIC "HDGLSEAL"

static void _len_in(hdgl_sub_t *u, uint64_t n) {
    uint8_t l[8];
    for (int k = 0; k < 8; k++) l[k] = (uint8_t)(n >> (8 * k));
    hdgl_sub_absorb(u, l, 8);
}
static void _chain_init(_chain_t *c, const char *key, size_t klen, uint32_t strand) {
    memset(c, 0, sizeof *c);
    hdgl_sub_reset(&c->u);
    _len_in(&c->u, klen);
    hdgl_sub_absorb(&c->u, key, klen);
    _len_in(&c->u, strand);
}
static void _chain_feed(_chain_t *c, const uint8_t *p, size_t n) {
    c->len += n;
    if (c->np) {
        while (c->np < 4 && n) { c->part[c->np++] = *p++; n--; }
        if (c->np < 4) return;
        hdgl_sub_absorb(&c->u, c->part, 4); c->np = 0;
    }
    size_t whole = n & ~(size_t)3;
    if (whole) hdgl_sub_absorb(&c->u, p, whole);
    for (size_t k = whole; k < n; k++) c->part[c->np++] = p[k];
}
/* several chains fed at once: four at a time side by side */
static void _chain_feed_many(_chain_t **c, const uint8_t **p, size_t *n, int m) {
    int k = 0;
    for (; k + 4 <= m; k += 4) {
        /* finish unfinished words first, so the four streams are word aligned */
        for (int j = 0; j < 4; j++) {
            _chain_t *x = c[k + j];
            if (!x->np) continue;
            size_t take = 4 - x->np; if (take > n[k + j]) take = n[k + j];
            _chain_feed(x, p[k + j], take); p[k + j] += take; n[k + j] -= take;
        }
        size_t common = (size_t)-1;
        for (int j = 0; j < 4; j++) { if (c[k + j]->np) common = 0; if (n[k + j] / 4 < common) common = n[k + j] / 4; }
        if (common) {
            hdgl_sub_t u[4]; const uint8_t *q[4];
            for (int j = 0; j < 4; j++) { u[j] = c[k + j]->u; q[j] = p[k + j]; }
            hdgl_sub_absorb4(u, q, common);
            for (int j = 0; j < 4; j++) { c[k + j]->u = u[j]; c[k + j]->len += 4 * common; p[k + j] += 4 * common; n[k + j] -= 4 * common; }
        }
        for (int j = 0; j < 4; j++) _chain_feed(c[k + j], p[k + j], n[k + j]);
    }
    for (; k < m; k++) _chain_feed(c[k], p[k], n[k]);
}
static void _chain_digest(const _chain_t *c, uint8_t out[20]) {
    hdgl_sub_t u = c->u;
    if (c->np) hdgl_sub_absorb(&u, c->part, c->np);        /* the zero-padded tail */
    _len_in(&u, c->len);
    hdgl_sub_squeeze(&u, out, 20);
}
static void _seal_sig(const zchg_store_t *store, const uint8_t (*dig)[20], uint32_t n,
                      uint64_t gen, const uint64_t *lens, uint8_t out[20]) {
    hdgl_sub_t u;
    hdgl_sub_reset(&u);
    _len_in(&u, store->secret_len);
    hdgl_sub_absorb(&u, store->cluster_secret, store->secret_len);
    _len_in(&u, gen);
    _len_in(&u, n);
    for (uint32_t s = 0; s < n; s++) { _len_in(&u, lens[s]); hdgl_sub_absorb(&u, dig[s], 20); }
    hdgl_sub_squeeze(&u, out, 20);
}
/* slot = magic 8 | gen 8 | n 4 | lens 8n | sig 20 | whole 8
 * "whole" is an unkeyed mix of the slot's other bytes: it tells a slot torn
 * by a crash during its own write (then the slot before it is used) from a
 * whole slot that does not match the strands (then nothing loads). */
static size_t _seal_slot_size(uint32_t n) { return 8 + 8 + 4 + 8 * (size_t)n + 20 + 8; }
static void _slot_whole(const uint8_t *slot, size_t sz, uint8_t out[8]) {
    hdgl_sub_t u;
    hdgl_sub_reset(&u);
    hdgl_sub_absorb(&u, slot, sz - 8);
    hdgl_sub_squeeze(&u, out, 8);
}

/* ---- one sign per statement ------------------------------------------------
 * Every statement gets its own sign: 32 bytes over exactly the bytes it wrote,
 * chained to the sign of the statement before it, kept in signs.hdgl (append
 * only). Built from the substrate's operators alone (nested keyed passes,
 * the inner result never shown):
 *
 *   strand pass   each strand the statement wrote: four lanes, each keyed
 *                 (secret, lane, strand, where its bytes start), take the
 *                 bytes as they are written; 32 bytes out (8 per lane)
 *   inner pass    four keyed lanes take the previous sign, the statement
 *                 number, and each strand's (number, start, length, 32 bytes)
 *   outer pass    four lanes keyed apart from the inner ones take the inner
 *                 32 bytes and the statement number; their 32 bytes are the sign
 *
 * A lane is one substrate register (Omega and the tower); four lanes keyed
 * apart run side by side. Before any lane is read it takes four blank words,
 * so no output is the tower's next step after the last input.
 *
 * signs.hdgl: "HDGLSIGN", u32 version, u32 strands, then one record per
 * statement: u64 number | u32 k | k x (u32 strand, u64 start, u64 length) |
 * sign[32] | whole[8]. "whole" is an unkeyed mix of the record's other bytes:
 * it tells a record torn by a crash (the last one: an unfinished statement,
 * cut off) from a whole record that does not match (nothing loads).
 * ------------------------------------------------------------------------- */
#define _SG_MAGIC  "HDGLSIGN"
#define _SG_VER    1
#define _SG_HDR    16
#define _SG_INNER  1
#define _SG_COMB   2
#define _SG_OUTER  3

typedef struct {
    hdgl_sub_t u[4];                        /* four lanes */
    uint8_t    part[4];
    uint32_t   np;
    uint64_t   len;
} _lane4_t;

typedef struct {
    _lane4_t  l;                            /* this statement's bytes of the strand */
    uint64_t  start;                        /* where they start */
    int       on;                           /* the statement wrote this strand */
} _sstrand_t;

typedef struct {
    _sstrand_t *st;                         /* one per strand */
    uint64_t   *vlen;                       /* bytes of each strand signed or being signed */
    uint64_t    stmt;                       /* number of the last statement signed */
    uint8_t     prev[32];                   /* its sign */
    uint64_t    flen;                       /* bytes of signs.hdgl in use */
    int         fd;                         /* signs.hdgl */
    int         on;                         /* signing in use (a secret is set) */
    int         bad;                        /* the database did not verify: writes refused */
    int         dirty;                      /* bytes written since the last sign */
    char        legacy[768];                /* seal.hdgl of a one-seal store, removed once adopted */
    hdgl_sub_t  key[3][4];                  /* each role's four lanes with the secret taken in (made once) */
} _seal_t;

static void _put64(uint8_t *p, uint64_t v);
/* a role's four lanes after the secret and (role, lane): the same for every
 * pass of that role, so taken in once per store */
static void _l4_key(hdgl_sub_t k[4], const char *secret, size_t slen, uint32_t role) {
    for (int j = 0; j < 4; j++) {
        hdgl_sub_reset(&k[j]);
        _len_in(&k[j], slen);
        hdgl_sub_absorb(&k[j], secret, slen);
        _len_in(&k[j], (uint64_t)role << 8 | (uint64_t)j);
    }
}
static void _l4_init(_lane4_t *L, const hdgl_sub_t k[4], const uint64_t *w, int nw) {
    uint8_t b[16];
    memcpy(L->u, k, sizeof L->u);
    L->np = 0; L->len = 0;
    for (int i = 0; i < nw; i++) _put64(b + 8 * i, w[i]);
    const uint8_t *q[4] = { b, b, b, b };
    hdgl_sub_absorb4(L->u, q, 2 * (size_t)nw);
}
static void _l4_feed(_lane4_t *L, const uint8_t *p, size_t n) {
    L->len += n;
    if (L->np) {
        while (L->np < 4 && n) { L->part[L->np++] = *p++; n--; }
        if (L->np < 4) return;
        for (int j = 0; j < 4; j++) hdgl_sub_absorb(&L->u[j], L->part, 4);
        L->np = 0;
    }
    size_t words = n / 4;
    if (words) { const uint8_t *q[4] = { p, p, p, p }; hdgl_sub_absorb4(L->u, q, words); }
    for (size_t k = 4 * words; k < n; k++) L->part[L->np++] = p[k];
}
static void _l4_final(const _lane4_t *L, uint8_t out[32]) {
    /* the zero-padded tail, the length, four blank words: the same words for
     * every lane, taken in side by side */
    uint8_t b[28] = { 0 };
    size_t o = 0;
    if (L->np) { memcpy(b, L->part, L->np); o = 4; }
    _put64(b + o, L->len);
    hdgl_sub_t u[4];
    memcpy(u, L->u, sizeof u);
    const uint8_t *q[4] = { b, b, b, b };
    hdgl_sub_absorb4(u, q, (o + 8 + 16) / 4);
    hdgl_sub_squeeze4(u, out, 8);
}
static void _put64(uint8_t *p, uint64_t v) { for (int k = 0; k < 8; k++) p[k] = (uint8_t)(v >> (8 * k)); }
static void _put32(uint8_t *p, uint32_t v) { for (int k = 0; k < 4; k++) p[k] = (uint8_t)(v >> (8 * k)); }
static uint64_t _get64(const uint8_t *p) { uint64_t v = 0; for (int k = 7; k >= 0; k--) v = v << 8 | p[k]; return v; }
static uint32_t _get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* the strand pass of strand s, from byte `start` */
static void _sstrand_begin(const hdgl_sub_t (*key)[4], _sstrand_t *x, uint32_t s, uint64_t start) {
    uint64_t w[2] = { s, start };
    _l4_init(&x->l, key[_SG_INNER - 1], w, 2);
    x->start = start; x->on = 1;
}

/* a statement's sign from its record body (number, k, entries) and its strands' 32 bytes */
static void _sign_of(const hdgl_sub_t (*key)[4], const uint8_t prev[32], const uint8_t *body, uint32_t k,
                     const uint8_t (*sd)[32], uint8_t out[32]) {
    uint64_t stmt = _get64(body);
    _lane4_t L;
    uint64_t w[2] = { stmt, k };
    _l4_init(&L, key[_SG_COMB - 1], w, 2);
    _l4_feed(&L, prev, 32);
    for (uint32_t i = 0; i < k; i++) {
        _l4_feed(&L, body + 12 + 20 * (size_t)i, 20);           /* strand, start, length */
        _l4_feed(&L, sd[i], 32);
    }
    uint8_t inner[32];
    _l4_final(&L, inner);
    _l4_init(&L, key[_SG_OUTER - 1], &stmt, 1);
    _l4_feed(&L, inner, 32);
    _l4_final(&L, out);
}
static size_t _sg_rec_size(uint32_t k) { return 12 + 20 * (size_t)k + 32 + 8; }
static void _sg_whole(const uint8_t *rec, size_t sz, uint8_t out[8]) {
    hdgl_sub_t u;
    hdgl_sub_reset(&u);
    hdgl_sub_absorb(&u, rec, sz - 8);
    hdgl_sub_squeeze(&u, out, 8);
}

/* end of a statement: sign the bytes it wrote and append the record */
static int _seal_write(zchg_store_t *store) {
    _seal_t *se = (_seal_t *)store->_seal;
    if (!se || !se->on || se->bad || !se->dirty) return 0;
    uint32_t n = store->strand_count, k = 0;
    for (uint32_t s = 0; s < n; s++) if (se->st[s].on) k++;
    se->dirty = 0;
    if (!k) return 0;
    size_t sz = _sg_rec_size(k);
    uint8_t *rec = malloc(sz + _SG_HDR);
    uint8_t (*sd)[32] = malloc(32 * (size_t)k);
    if (!rec || !sd) { free(rec); free(sd); return -1; }
    uint8_t *r = rec + _SG_HDR;
    _put64(r, se->stmt + 1); _put32(r + 8, k);
    uint32_t i = 0;
    for (uint32_t s = 0; s < n; s++) {
        _sstrand_t *x = &se->st[s];
        if (!x->on) continue;
        uint8_t *e = r + 12 + 20 * (size_t)i;
        _put32(e, s); _put64(e + 4, x->start); _put64(e + 12, x->l.len);
        _l4_final(&x->l, sd[i]);
        x->on = 0; i++;
    }
    uint8_t sign[32];
    _sign_of((const hdgl_sub_t (*)[4])se->key, se->prev, r, k, (const uint8_t (*)[32])sd, sign);
    memcpy(r + sz - 40, sign, 32);
    _sg_whole(r, sz, r + sz - 8);
    uint8_t *w = r; size_t wn = sz; off_t at = (off_t)se->flen;
    if (se->flen == 0) {                                         /* the file's header first */
        memcpy(rec, _SG_MAGIC, 8); _put32(rec + 8, _SG_VER); _put32(rec + 12, n);
        w = rec; wn = sz + _SG_HDR; at = 0;
    }
    ssize_t got = pwrite(se->fd, w, wn, at);
    free(rec); free(sd);
    if (got != (ssize_t)wn) return -1;
    se->flen = (uint64_t)at + wn;
    se->stmt++;
    memcpy(se->prev, sign, 32);
    return 0;
}

static void _seal_free(zchg_store_t *store) {
    _seal_t *se = (_seal_t *)store->_seal;
    if (!se) return;
    if (se->fd >= 0) close(se->fd);
    free(se->st); free(se->vlen); free(se);
    store->_seal = NULL;
}

/* bytes of strand s, as they are written, into this statement's strand pass */
static void _sign_take(zchg_store_t *store, uint32_t s, const uint8_t *p, size_t n) {
    _seal_t *se = (_seal_t *)store->_seal;
    if (!se || !se->on || se->bad || !n) return;
    _sstrand_t *x = &se->st[s];
    if (!x->on) _sstrand_begin((const hdgl_sub_t (*)[4])se->key, x, s, se->vlen[s]);
    _l4_feed(&x->l, p, n);
    se->vlen[s] += n;
    se->dirty = 1;
}

/* write one strand's buffer, taking it into the statement's sign first */
static int _wbuf_flush(zchg_store_t *store, uint32_t s) {
    _strand_wbuf_t *wb = &((_strand_wbuf_t *)store->_wbuf)[s];
    if (wb->len == 0) return 0;
    _seal_t *se = (_seal_t *)store->_seal;
    if (se && se->bad) { wb->len = 0; wb->count = 0; return -1; }
    int fd = store->strand_fd[s];
    _sign_take(store, s, wb->data, wb->len);
    if (lseek(fd, 0, SEEK_END) < 0) return -1;
    ssize_t nw = write(fd, wb->data, wb->len);
    int ok = (nw == (ssize_t)wb->len) ? 0 : -1;
    wb->len   = 0;
    wb->count = 0;
    return ok;
}

/* write every strand, then the statement's sign */
static int _flush_all(zchg_store_t *store) {
    _strand_wbuf_t *wb = (_strand_wbuf_t *)store->_wbuf;
    if (!wb) return 0;
    int rc = 0;
    for (uint32_t s = 0; s < store->strand_count; s++)
        if (_wbuf_flush(store, s) != 0) rc = -1;
    if (_seal_write(store) != 0) rc = -1;
    return rc;
}

/* make room for one frame of `need` bytes at the end of the strand buffer and
 * return where it goes (the caller fills it in place: no extra copy). A full
 * buffer is written early, without a seal: if the statement does not finish,
 * those bytes are cut off at the next open. */
static uint8_t *_wbuf_reserve(zchg_store_t *store, uint32_t s, size_t need) {
    _strand_wbuf_t *wb = &((_strand_wbuf_t *)store->_wbuf)[s];
    if (wb->len + need > wb->cap) {
        size_t new_cap = wb->cap ? wb->cap * 2 : 4096;
        while (new_cap < wb->len + need) new_cap *= 2;
        if (new_cap > WBUF_MAX_BYTES && wb->len > 0) {
            if (_wbuf_flush(store, s) != 0) return NULL;
            new_cap = wb->cap >= need ? wb->cap : need * 2;
        }
        if (new_cap != wb->cap) {
            uint8_t *p = (uint8_t *)realloc(wb->data, new_cap);
            if (!p) return NULL;
            wb->data = p;
            wb->cap  = new_cap;
        }
    }
    uint8_t *at = wb->data + wb->len;
    wb->len += need;
    wb->count++;
    return at;
}

/* ============================================================================
 * Strand naming
 * ============================================================================ */

static const char *_STRAND_NAMES_8[8] = {
    "Point", "Line", "Triangle", "Tetrahedron",
    "Pentachoron", "Hexacross", "Heptacube", "Octacube",
};

/* Build the strand file path for strand s.
 * Strands 0-7 use geometric names; strands 8+ use strand_N.hdgl. */
static void _strand_path(char *out, size_t out_size,
                          const char *store_dir, uint32_t s)
{
    if (s < 8) {
        static const char *names[8] = {
            "point","line","triangle","tetrahedron",
            "pentachoron","hexacross","heptacube","octacube"
        };
        snprintf(out, out_size, "%s/strand_%u_%s.hdgl", store_dir, s, names[s]);
    } else {
        snprintf(out, out_size, "%s/strand_%u.hdgl", store_dir, s);
    }
}

/* ============================================================================
 * EMA fixed-point encoding (24.8 format, range 0–1 → 0–256)
 * ============================================================================ */
#define _W_TO_FP(w)   ((uint32_t)((w) * 256.0))
#define _FP_TO_W(fp)  ((double)(fp) / 256.0)

/* phi_addr split: low 32 bits → authority_ep, high 32 bits → source_ip */
#define _ADDR_LO(a)   ((uint32_t)((a) & 0xFFFFFFFFULL))
#define _ADDR_HI(a)   ((uint32_t)(((a) >> 32) & 0xFFFFFFFFULL))
#define _ADDR_JOIN(lo, hi) (((uint64_t)(hi) << 32) | (uint64_t)(lo))

/* ============================================================================
 * Dynamic hash table helpers
 * ============================================================================ */

/* Fibonacci hash — fast, good distribution */
static uint32_t _slot(uint64_t phi_addr, uint32_t cap) {
    uint64_t h = phi_addr * 0x9e3779b97f4a7c15ULL;
    return (uint32_t)((h >> 32) & (cap - 1));
}

/* Find slot for phi_addr in index[cap]. Returns pointer-to-slot or NULL if
 * the table is completely full (should only happen if cap=0 or caller forgot
 * to rehash — in normal use load factor is kept below 75%). */
static zchg_store_record_t **_index_slot(zchg_store_record_t **index,
                                          uint32_t cap, uint64_t phi_addr)
{
    if (!index || cap == 0) return NULL;
    uint32_t s = _slot(phi_addr, cap);
    for (uint32_t i = 0; i < cap; i++) {
        uint32_t idx = (s + i) & (cap - 1);
        if (index[idx] == NULL)              return &index[idx];
        if (index[idx]->phi_addr == phi_addr) return &index[idx];
    }
    return NULL;
}

static zchg_store_record_t *_index_find(zchg_store_record_t **index,
                                         uint32_t cap, uint64_t phi_addr)
{
    if (!index || cap == 0) return NULL;
    uint32_t s = _slot(phi_addr, cap);
    for (uint32_t i = 0; i < cap; i++) {
        uint32_t idx = (s + i) & (cap - 1);
        if (index[idx] == NULL)               return NULL;
        if (index[idx]->phi_addr == phi_addr) return index[idx];
    }
    return NULL;
}

/* Double the index capacity and re-probe all existing records.
 * Returns ZCHG_OK or ZCHG_ERR_INDEX_OOM. */
static int _index_rehash(zchg_store_t *store) {
    uint32_t new_cap = store->index_cap * 2;
    if (new_cap > ZCHG_STORE_INDEX_CAP_MAX || new_cap == 0) {
        return ZCHG_ERR_INDEX_OOM;
    }

    zchg_store_record_t **new_index =
        (zchg_store_record_t **)calloc(new_cap, sizeof(*new_index));
    if (!new_index) return ZCHG_ERR_INDEX_OOM;

    for (uint32_t i = 0; i < store->index_cap; i++) {
        if (!store->index[i]) continue;
        zchg_store_record_t **slot =
            _index_slot(new_index, new_cap, store->index[i]->phi_addr);
        if (!slot) {
            free(new_index);
            return ZCHG_ERR_INDEX_OOM;
        }
        *slot = store->index[i];
    }

    free(store->index);
    store->index     = new_index;
    store->index_cap = new_cap;
    return ZCHG_OK;
}

/* Check load factor and rehash if needed. Called before every insert. */
static int _index_maybe_rehash(zchg_store_t *store) {
    if (store->index_used * 100 >= store->index_cap * ZCHG_STORE_LOAD_FACTOR_REHASH)
        return _index_rehash(store);
    return ZCHG_OK;
}

/* ============================================================================
 * Strand routing — arbitrary count
 * ============================================================================ */

static uint32_t _strand_of(uint64_t phi_addr, uint32_t strand_count) {
    return (uint32_t)(phi_addr & (strand_count - 1));
}

/* ============================================================================
 * Shard routing
 * ============================================================================ */

uint32_t zchg_store_shard_of(const char *key, uint32_t shard_count) {
    if (!key || shard_count <= 1) return 0;
    uint64_t phi = zchg_compute_phi_tau(key, strlen(key));
    /* High 32 bits of phi_addr for shard routing (low bits used for strand) */
    return (uint32_t)((phi >> 32) % shard_count);
}

/* ============================================================================
 * Payload encoding / decoding (unchanged from v0.1)
 * ============================================================================
 *  Layout: [type_len:1][type:N][ref_len:1][ref:M][json payload:rest]
 */

/* v0.3 flags live in the top bits of the type_len byte (type_len <= 31,
 * so bits 5..7 were always zero in v0.1/v0.2 frames):
 *   0x80  the logical key follows the ref: [key_len:2 LE][key bytes]
 *   0x40  tombstone: the key was deleted (payload is empty)
 * v0.2 frames carry neither flag and decode exactly as before. */
#define _PF_KEY   0x80
#define _PF_TOMB  0x40
#define _PF_MASK  0x1F

static int _decode_payload(const uint8_t *buf, size_t buf_len,
                            char *out_type,
                            char *out_ref,
                            char **out_key, int *out_tomb,
                            char **out_json, size_t *out_json_len)
{
    if (!buf || buf_len < 2) return -1;
    const uint8_t *p   = buf;
    const uint8_t *end = buf + buf_len;

    uint8_t flags    = *p;
    uint8_t type_len = (uint8_t)(*p++ & _PF_MASK);
    if (p + type_len >= end) return -1;
    memset(out_type, 0, ZCHG_STORE_TYPE_MAX + 1);
    if (type_len) memcpy(out_type, p, type_len);
    p += type_len;

    uint8_t ref_len = *p++;
    if (ref_len > 16 || p + ref_len > end) return -1;
    memset(out_ref, 0, ZCHG_STORE_REF_LEN);
    if (ref_len) memcpy(out_ref, p, ref_len);
    p += ref_len;

    *out_key  = NULL;
    *out_tomb = (flags & _PF_TOMB) ? 1 : 0;
    if (flags & _PF_KEY) {
        if (p + 2 > end) return -1;
        size_t kl = (size_t)p[0] | ((size_t)p[1] << 8);
        p += 2;
        if (p + kl > end) return -1;
        char *k = (char *)malloc(kl + 1);
        if (!k) return -1;
        memcpy(k, p, kl); k[kl] = '\0';
        *out_key = k;
        p += kl;
    }

    size_t json_len = (size_t)(end - p);
    char *json = (char *)malloc(json_len + 1);
    if (!json) { free(*out_key); *out_key = NULL; return -1; }
    if (json_len) memcpy(json, p, json_len);
    json[json_len] = '\0';
    *out_json     = json;
    *out_json_len = json_len;
    return 0;
}

/* Per-type row lists (v0.3) */
typedef struct {
    char                  type[ZCHG_STORE_TYPE_MAX + 1];
    zchg_store_record_t **recs;
    size_t                n, cap;
    uint64_t              ver;      /* bumps on every change to a row of this type */
    zchg_store_record_t **log;      /* the row behind each bump since log_from (NULL: a row left the type) */
    size_t                nlog, logcap;
    uint64_t              log_from;
} _type_list_t;

#define _TYPE_LOG_MAX 65536
static void _type_note(_type_list_t *t, zchg_store_record_t *r) {
    t->ver++;
    if (t->nlog == _TYPE_LOG_MAX) { t->nlog = 0; t->log_from = t->ver - 1; }   /* full: older readers rebuild */
    if (t->nlog == t->logcap) {
        size_t nc = t->logcap ? t->logcap * 2 : 256;
        zchg_store_record_t **n = (zchg_store_record_t **)realloc(t->log, sizeof(*n) * nc);
        if (!n) { t->nlog = 0; t->log_from = t->ver; return; }
        t->log = n; t->logcap = nc;
    }
    t->log[t->nlog++] = r;
}

static _type_list_t *_type_list(zchg_store_t *store, const char *type, int create) {
    _type_list_t *tl = (_type_list_t *)store->_types;
    for (uint32_t i = 0; i < store->_ntypes; i++)
        if (strncmp(tl[i].type, type, ZCHG_STORE_TYPE_MAX) == 0) return &tl[i];
    if (!create) return NULL;
    if (store->_ntypes == store->_types_cap) {
        uint32_t nc = store->_types_cap ? store->_types_cap * 2 : 8;
        _type_list_t *n = (_type_list_t *)realloc(store->_types, sizeof(_type_list_t) * nc);
        if (!n) return NULL;
        store->_types = n; store->_types_cap = nc; tl = n;
    }
    _type_list_t *t = &tl[store->_ntypes++];
    memset(t, 0, sizeof *t);
    memcpy(t->type, type, strnlen(type, ZCHG_STORE_TYPE_MAX));
    return t;
}

static int _type_add(zchg_store_t *store, zchg_store_record_t *r) {
    _type_list_t *t = _type_list(store, r->record_type, 1);
    if (!t) return -1;
    if (t->n == t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 64;
        zchg_store_record_t **n = (zchg_store_record_t **)realloc(t->recs, sizeof(*n) * nc);
        if (!n) return -1;
        t->recs = n; t->cap = nc;
    }
    t->recs[t->n++] = r;
    _type_note(t, r);
    return 0;
}

static void _type_remove(zchg_store_t *store, zchg_store_record_t *r) {
    _type_list_t *t = _type_list(store, r->record_type, 0);
    if (!t) return;
    _type_note(t, NULL);
    for (size_t i = 0; i < t->n; i++)
        if (t->recs[i] == r) { t->recs[i] = t->recs[--t->n]; return; }
}

uint64_t zchg_store_type_version(zchg_store_t *store, const char *record_type) {
    if (!store || !record_type) return 0;
    _type_list_t *t = _type_list(store, record_type, 0);
    return t ? t->ver : 0;
}

size_t zchg_store_type_changes(zchg_store_t *store, const char *record_type, uint64_t since,
                               zchg_store_record_t ***out) {
    if (out) *out = NULL;
    if (!store || !record_type) return (size_t)-1;
    _type_list_t *t = _type_list(store, record_type, 0);
    if (!t) return since == 0 ? 0 : (size_t)-1;
    if (since > t->ver || since < t->log_from) return (size_t)-1;
    if (out) *out = t->log + (since - t->log_from);
    return (size_t)(t->ver - since);
}

size_t zchg_store_type_rows(zchg_store_t *store, const char *record_type,
                            zchg_store_record_t ***out) {
    if (out) *out = NULL;
    if (!store || !record_type) return 0;
    _type_list_t *t = _type_list(store, record_type, 0);
    if (!t) return 0;
    if (out) *out = t->recs;
    return t->n;
}

/* Apply one decoded frame to the in-memory index (boot scan and put share
 * this). Takes ownership of key and json. */
/* Records come from slabs of 1024, handed out in order and freed together
 * at close (a record lives as long as the store). Rows written one after
 * another sit next to each other in memory. */
#define _REC_SLAB 1024
typedef struct _rec_slab { struct _rec_slab *next; size_t used; zchg_store_record_t r[_REC_SLAB]; } _rec_slab_t;
static zchg_store_record_t *_rec_alloc(zchg_store_t *store) {
    _rec_slab_t *sl = (_rec_slab_t *)store->_slabs;
    if (!sl || sl->used == _REC_SLAB) {
        _rec_slab_t *n = (_rec_slab_t *)calloc(1, sizeof(_rec_slab_t));
        if (!n) return NULL;
        n->next = sl; store->_slabs = n; sl = n;
    }
    return &sl->r[sl->used++];
}
static void _rec_slabs_free(zchg_store_t *store) {
    _rec_slab_t *sl = (_rec_slab_t *)store->_slabs;
    while (sl) { _rec_slab_t *nx = sl->next; free(sl); sl = nx; }
    store->_slabs = NULL;
}

static int _index_apply(zchg_store_t *store, uint32_t strand, uint64_t phi_addr,
                        const char *type, const char *ref, char *key, int tomb,
                        char *json, size_t json_len, uint64_t ts, double authority,
                        int ema_on_existing)
{
    if (_index_maybe_rehash(store) != ZCHG_OK) { free(key); free(json); return ZCHG_ERR_INDEX_OOM; }
    zchg_store_record_t **slot = _index_slot(store->index, store->index_cap, phi_addr);
    if (!slot) { free(key); free(json); return ZCHG_ERR; }

    zchg_store_record_t *r = *slot;
    int was_new = (r == NULL);
    char new_type[ZCHG_STORE_TYPE_MAX + 1] = {0};
    if (type) memcpy(new_type, type, strnlen(type, ZCHG_STORE_TYPE_MAX));
    if (r && strncmp(r->record_type, new_type, ZCHG_STORE_TYPE_MAX) != 0) _type_remove(store, r);
    else if (r) was_new = -1;                     /* same type: already listed */
    if (r == NULL) {
        r = _rec_alloc(store);
        if (!r) { free(key); free(json); return ZCHG_ERR; }
        r->phi_addr  = phi_addr;
        r->strand_id = strand;
        r->deleted   = 1;               /* counted live below */
        *slot = r;
        store->index_used++;
    } else if (ema_on_existing) {
        authority = ZCHG_STORE_EMA_ALPHA * 1.0
                    + (1.0 - ZCHG_STORE_EMA_ALPHA) * r->authority_w;
    }

    if (r->deleted && !tomb) store->strands[strand].record_count++;
    if (!r->deleted && tomb && store->strands[strand].record_count)
        store->strands[strand].record_count--;
    r->deleted = (uint8_t)(tomb ? 1 : 0);

    free(r->payload);
    if (r->_cols) { free(r->_cols); r->_cols = NULL; }
    if (key) { free(r->key); r->key = key; }   /* a v0.2 frame keeps any key we had */
    memset(r->record_type, 0, sizeof(r->record_type));
    memset(r->lattice_ref, 0, sizeof(r->lattice_ref));
    if (type) memcpy(r->record_type, type, strnlen(type, ZCHG_STORE_TYPE_MAX));
    if (ref)  memcpy(r->lattice_ref, ref, strnlen(ref, 16));
    r->authority_w = authority;
    r->payload     = json;
    r->payload_len = json_len;
    r->last_ts     = ts;
    if (was_new != -1) { if (_type_add(store, r) != 0) return ZCHG_ERR; }
    else { _type_list_t *t = _type_list(store, r->record_type, 0); if (t) _type_note(t, r); }
    return ZCHG_OK;
}

/* ============================================================================
 * Millisecond timestamp
 * ============================================================================ */

static uint64_t _now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

/* ============================================================================
 * Boot scan — read strand file, reconstruct lattice index
 * ============================================================================ */

/* one frame of either format, read from a buffer */
typedef struct {
    int       sealed;                       /* 1: v4 compact frame, 0: legacy signed frame */
    uint8_t   type;
    uint32_t  reserved, addr_lo, addr_hi, payload_len;
    uint64_t  timestamp;
    const uint8_t *hdr, *payload;
    size_t    hdr_len;
} _fr_t;

/* next frame at *off; 1 = a whole frame, 0 = the end (or a torn tail) */
static int _next_frame(const uint8_t *buf, size_t len, size_t *off, _fr_t *f) {
    size_t o = *off;
    if (o >= len) return 0;
    if (buf[o] == _SF_VER) {
        _sframe_hdr_t h;
        if (len - o < sizeof h) return 0;
        memcpy(&h, buf + o, sizeof h);
        if (h.payload_len > zchg_FRAME_MAX_PAYLOAD || len - o - sizeof h < h.payload_len) return 0;
        f->sealed = 1; f->type = h.type; f->reserved = h.reserved; f->addr_lo = h.addr_lo;
        f->addr_hi = h.addr_hi; f->payload_len = h.payload_len; f->timestamp = h.timestamp;
        f->hdr_len = sizeof h;
    } else {
        zchg_frame_header_t h;
        if (len - o < sizeof h) return 0;
        memcpy(&h, buf + o, sizeof h);
        if (h.payload_len > zchg_FRAME_MAX_PAYLOAD || len - o - sizeof h < h.payload_len) return 0;
        f->sealed = 0; f->type = h.version == zchg_FRAME_VERSION ? h.type : 0; f->reserved = h.reserved;
        f->addr_lo = h.authority_ep; f->addr_hi = h.source_ip; f->payload_len = h.payload_len;
        f->timestamp = h.timestamp; f->hdr_len = sizeof h;
    }
    f->hdr = buf + o;
    f->payload = buf + o + f->hdr_len;
    *off = o + f->hdr_len + f->payload_len;
    return 1;
}

/* a legacy frame's own signature (stores written before the one seal) */
static int _legacy_ok(const zchg_store_t *store, const _fr_t *f) {
    zchg_frame_t frame;
    memset(&frame, 0, sizeof frame);
    memcpy(&frame.header, f->hdr, sizeof frame.header);
    frame.payload = (uint8_t *)f->payload;
    frame.payload_len = f->payload_len;
    return zchg_hmac_verify_frame(&frame, store->cluster_secret, store->secret_len) == 0;
}

/* load the first `len` bytes of a strand into the index */
static void _load_strand(zchg_store_t *store, uint32_t strand_id, const uint8_t *buf, size_t len) {
    size_t off = 0;
    _fr_t f;
    uint64_t frame_count = 0;
    while (_next_frame(buf, len, &off, &f)) {
        if (f.type != ZCHG_FRAME_STORE || f.payload_len == 0) continue;
        frame_count++;
        char    rec_type[ZCHG_STORE_TYPE_MAX + 1];
        char    rec_ref[ZCHG_STORE_REF_LEN];
        char   *rec_key = NULL, *rec_json = NULL;
        int     rec_tomb = 0;
        size_t  rec_json_len = 0;
        if (_decode_payload(f.payload, f.payload_len, rec_type, rec_ref, &rec_key, &rec_tomb,
                            &rec_json, &rec_json_len) != 0) continue;
        _index_apply(store, strand_id, _ADDR_JOIN(f.addr_lo, f.addr_hi), rec_type, rec_ref, rec_key,
                     rec_tomb, rec_json, rec_json_len, f.timestamp, _FP_TO_W(f.reserved), 1);
    }
    store->strands[strand_id].frame_count += frame_count;
}

static uint8_t *_read_all(int fd, size_t *len) {
    struct stat st;
    *len = 0;
    if (fstat(fd, &st) != 0) return NULL;
    size_t n = (size_t)st.st_size;
    uint8_t *buf = malloc(n ? n : 1);
    if (!buf) return NULL;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, buf + got, n - got, (off_t)got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    *len = got;
    return buf;
}

/* a one-seal store (the format before signs): check its seal.
 * -1 no seal slot at all, 0 a seal that does not match, 1 matches (len cut to
 * the sealed lengths) */
static int _legacy_seal(zchg_store_t *store, int fd, uint8_t **buf, size_t *len) {
    uint32_t n = store->strand_count;
    size_t sz = _seal_slot_size(n);
    uint8_t *slots = calloc(2, sz);
    if (!slots) return 0;
    ssize_t got = pread(fd, slots, 2 * sz, 0);
    int have[2] = { 0, 0 }, whole[2] = { 0, 0 };
    uint64_t g[2] = { 0, 0 };
    for (int i = 0; i < 2; i++)
        if (got >= (ssize_t)((i + 1) * sz) && memcmp(slots + i * sz, _SEAL_MAGIC, 8) == 0) {
            uint8_t w[8];
            have[i] = 1; memcpy(&g[i], slots + i * sz + 8, 8);
            _slot_whole(slots + i * sz, sz, w);
            whole[i] = memcmp(w, slots + (i + 1) * sz - 8, 8) == 0;
        }
    int pick = -1;
    if (whole[0] && whole[1]) pick = g[1] > g[0];
    else if (whole[0]) pick = 0;
    else if (whole[1]) pick = 1;
    int r = !have[0] && !have[1] ? -1 : 0;
    if (pick >= 0) {
        const uint8_t *slot = slots + pick * sz;
        uint32_t sn; memcpy(&sn, slot + 16, 4);
        uint64_t gen; memcpy(&gen, slot + 8, 8);
        uint64_t *lens = malloc(8 * (size_t)n);
        uint8_t (*dig)[20] = malloc(sizeof(*dig) * n);
        _chain_t *ch = calloc(n, sizeof(_chain_t));
        if (sn == n && lens && dig && ch) {
            memcpy(lens, slot + 20, 8 * (size_t)n);
            int ok = 1;
            for (uint32_t s = 0; s < n && ok; s++) if (lens[s] > len[s]) ok = 0;
            if (ok) {
                _chain_t *c[64]; const uint8_t *p[64]; size_t m[64]; int k = 0;
                for (uint32_t s = 0; s < n; s++) {
                    _chain_init(&ch[s], store->cluster_secret, store->secret_len, s);
                    c[k] = &ch[s]; p[k] = buf[s]; m[k] = (size_t)lens[s]; k++;
                    if (k == 64) { _chain_feed_many(c, p, m, k); k = 0; }
                }
                if (k) _chain_feed_many(c, p, m, k);
                for (uint32_t s = 0; s < n; s++) _chain_digest(&ch[s], dig[s]);
                uint8_t sig[20];
                _seal_sig(store, (const uint8_t (*)[20])dig, n, gen, lens, sig);
                uint8_t d = 0;
                for (int i = 0; i < 20; i++) d |= sig[i] ^ slot[20 + 8 * (size_t)n + i];
                if (d == 0) { r = 1; for (uint32_t s = 0; s < n; s++) len[s] = (size_t)lens[s]; }
            }
        }
        free(lens); free(dig); free(ch);
    }
    free(slots);
    return r;
}

/* check signs.hdgl record by record against the strands.
 * 1: every whole record matches (vlen = the signed lengths, *flen = the bytes
 * of the file in use; a torn last record is left out); 0: something does not */
static int _signs_check(zchg_store_t *store, const uint8_t *f, size_t fl, uint8_t **buf, size_t *len) {
    _seal_t *se = (_seal_t *)store->_seal;
    uint32_t n = store->strand_count;
    for (uint32_t s = 0; s < n; s++) se->vlen[s] = 0;
    se->stmt = 0; memset(se->prev, 0, 32); se->flen = 0;
    if (fl < _SG_HDR) return 0;
    if (memcmp(f, _SG_MAGIC, 8) != 0 || _get32(f + 8) != _SG_VER || _get32(f + 12) != n) return 0;
    size_t off = _SG_HDR;
    uint8_t (*sd)[32] = malloc(32 * (size_t)n);
    if (!sd) return 0;
    int ok = 1;
    while (off < fl) {
        if (fl - off < 12) break;                                 /* torn */
        uint32_t k = _get32(f + off + 8);
        if (k == 0 || k > n) {                                    /* torn into zeros, or altered */
            for (size_t i = off; i < fl; i++) if (f[i]) { ok = 0; break; }
            break;
        }
        size_t sz = _sg_rec_size(k);
        if (fl - off < sz) break;                                 /* torn */
        const uint8_t *r = f + off;
        uint8_t w[8];
        _sg_whole(r, sz, w);
        if (memcmp(w, r + sz - 8, 8) != 0) { if (off + sz < fl) ok = 0; break; }   /* only the last may be torn */
        if (_get64(r) != se->stmt + 1) { ok = 0; break; }
        uint32_t last = 0;
        for (uint32_t i = 0; i < k && ok; i++) {
            const uint8_t *e = r + 12 + 20 * (size_t)i;
            uint32_t s = _get32(e);
            uint64_t start = _get64(e + 4), l = _get64(e + 12);
            if (s >= n || (i && s <= last) || start != se->vlen[s] || l == 0 || start + l > len[s] || start + l < start) { ok = 0; break; }
            last = s;
            _sstrand_t x;
            _sstrand_begin((const hdgl_sub_t (*)[4])se->key, &x, s, start);
            _l4_feed(&x.l, buf[s] + start, (size_t)l);
            _l4_final(&x.l, sd[i]);
        }
        if (!ok) break;
        uint8_t sign[32], d = 0;
        _sign_of((const hdgl_sub_t (*)[4])se->key, se->prev, r, k, (const uint8_t (*)[32])sd, sign);
        for (int i = 0; i < 32; i++) d |= sign[i] ^ r[sz - 40 + i];
        if (d) { ok = 0; break; }
        for (uint32_t i = 0; i < k; i++) {
            const uint8_t *e = r + 12 + 20 * (size_t)i;
            se->vlen[_get32(e)] = _get64(e + 4) + _get64(e + 12);
        }
        se->stmt++; memcpy(se->prev, sign, 32);
        off += sz;
    }
    free(sd);
    se->flen = off;
    return ok;
}

/* Boot: read every strand, check every statement's sign, load.
 *   no secret            - load every frame, no checks, no signs
 *   signs match          - cut off any unsigned tail (an unfinished statement), load
 *   no signed statement yet:
 *     one seal (seal.hdgl) - a store from before the signs: check its seal once;
 *                            if it matches, load it and sign it as statement 1
 *     legacy frames only   - a store from before the seal: check each frame's own
 *                            signature once; if all pass, load it and sign it
 *     new frames only      - the first statement did not finish (signs.hdgl was
 *                            begun): cut off; without signs.hdgl: refuse
 *     nothing              - a new store
 *   otherwise            - load nothing, refuse writes */
static int _boot(zchg_store_t *store) {
    uint32_t n = store->strand_count;
    uint8_t **buf = calloc(n, sizeof *buf);
    size_t *len = calloc(n, sizeof *len);
    uint8_t *f = NULL; size_t fl = 0;
    if (!buf || !len) { free(buf); free(len); return -1; }
    int rc = 0;
    for (uint32_t s = 0; s < n; s++) {
        buf[s] = _read_all(store->strand_fd[s], &len[s]);
        if (!buf[s]) { rc = -1; goto out; }
    }
    _seal_t *se = (_seal_t *)store->_seal;
    if (!se) {
        for (uint32_t s = 0; s < n; s++) _load_strand(store, s, buf[s], len[s]);
        goto out;
    }
    f = _read_all(se->fd, &fl);
    if (!f) { rc = -1; goto out; }
    int begun = fl >= _SG_HDR, adopt = 0;
    if (begun && !_signs_check(store, f, fl, buf, len)) { se->bad = 1; goto out; }
    if (!begun) { se->stmt = 0; se->flen = 0; memset(se->prev, 0, 32); for (uint32_t s = 0; s < n; s++) se->vlen[s] = 0; }
    if (se->stmt > 0) {
        for (uint32_t s = 0; s < n; s++) len[s] = (size_t)se->vlen[s];
    } else {
        char path[768];
        snprintf(path, sizeof path, "%s/seal.hdgl", store->store_dir);
        int lfd = open(path, O_RDONLY);
        int r = lfd >= 0 ? _legacy_seal(store, lfd, buf, len) : -1;
        if (lfd >= 0) close(lfd);
        if (r == 0) { se->bad = 1; goto out; }
        if (r == 1) adopt = 1;
        else {
            int old = 0, neu = 0, fail = 0;
            for (uint32_t s = 0; s < n && !fail; s++) {
                size_t off = 0; _fr_t fr;
                while (_next_frame(buf[s], len[s], &off, &fr)) {
                    if (fr.sealed) neu = 1;
                    else if (_legacy_ok(store, &fr)) old = 1;
                    else { fail = 1; break; }
                }
                if (off != len[s]) neu = 1;                /* bytes that are not whole frames */
            }
            if (fail || (old && neu) || (neu && !begun)) { se->bad = 1; goto out; }
            if (neu) for (uint32_t s = 0; s < n; s++) len[s] = 0;     /* the unfinished first statement */
            if (old) adopt = 1;
        }
        if (lfd >= 0) snprintf(se->legacy, sizeof se->legacy, "%s", path);
    }
    if (fl > se->flen && ftruncate(se->fd, (off_t)se->flen) != 0) rc = -1;   /* a torn record */
    if (se->flen < _SG_HDR) {                      /* the file's header, before any statement */
        uint8_t h[_SG_HDR];
        memcpy(h, _SG_MAGIC, 8); _put32(h + 8, _SG_VER); _put32(h + 12, n);
        if (pwrite(se->fd, h, _SG_HDR, 0) != _SG_HDR) rc = -1;
        else se->flen = _SG_HDR;
    }
    for (uint32_t s = 0; s < n; s++) {
        struct stat st;
        if (fstat(store->strand_fd[s], &st) == 0 && (uint64_t)st.st_size > len[s])
            if (ftruncate(store->strand_fd[s], (off_t)len[s]) != 0) rc = -1;
        _load_strand(store, s, buf[s], len[s]);
    }
    se->dirty = 0;
    if (adopt) {                                   /* sign what was there as statement 1 */
        for (uint32_t s = 0; s < n; s++) _sign_take(store, s, buf[s], len[s]);
        if (_seal_write(store) != 0) rc = -1;
    }
    if (se->legacy[0] && rc == 0) unlink(se->legacy);   /* its seal is no longer the store's */
out:
    for (uint32_t s = 0; s < n; s++) free(buf[s]);
    free(buf); free(len); free(f);
    return rc;
}

/* ============================================================================
 * Utility: round up to power of 2
 * ============================================================================ */

static uint32_t _pow2_ceil(uint32_t v) {
    if (v == 0) return 1;
    v--;
    v |= v >> 1; v |= v >> 2; v |= v >> 4; v |= v >> 8; v |= v >> 16;
    return v + 1;
}

/* ============================================================================
 * zchg_store_open_ex  (full v0.2 implementation)
 * ============================================================================ */

int zchg_store_open_ex(zchg_store_t *store,
                        const char   *store_dir,
                        const char   *cluster_secret,
                        size_t        secret_len,
                        uint32_t      strand_count,
                        uint32_t      index_cap_hint,
                        uint32_t      shard_id,
                        uint32_t      shard_count)
{
    if (!store || !store_dir) return -1;
    memset(store, 0, sizeof(*store));

    /* Resolve and validate strand_count */
    if (strand_count == 0) strand_count = ZCHG_STORE_STRAND_COUNT_DEFAULT;
    strand_count = _pow2_ceil(strand_count);
    if (strand_count > ZCHG_STORE_STRAND_COUNT_MAX) {
        fprintf(stderr, "[HDGL-sql] strand_count %u exceeds max %u\n",
                strand_count, ZCHG_STORE_STRAND_COUNT_MAX);
        return -1;
    }

    /* Resolve and validate index_cap_hint */
    if (index_cap_hint == 0) index_cap_hint = ZCHG_STORE_INDEX_CAP_DEFAULT;
    index_cap_hint = _pow2_ceil(index_cap_hint);
    if (index_cap_hint > ZCHG_STORE_INDEX_CAP_MAX) index_cap_hint = ZCHG_STORE_INDEX_CAP_MAX;

    /* Shard routing */
    if (shard_count == 0) shard_count = 1;
    if (shard_id >= shard_count) {
        fprintf(stderr, "[HDGL-sql] shard_id %u >= shard_count %u\n",
                shard_id, shard_count);
        return -1;
    }

    strncpy(store->store_dir, store_dir, sizeof(store->store_dir) - 1);
    store->cluster_secret = cluster_secret;
    store->secret_len     = secret_len;
    store->strand_count   = strand_count;
    store->shard_id       = shard_id;
    store->shard_count    = shard_count;
    store->index_cap      = index_cap_hint;
    store->index_used     = 0;

    /* Allocate heap arrays */
    store->strand_fd = (int *)calloc(strand_count, sizeof(int));
    store->strands   = (zchg_strand_signal_t *)calloc(strand_count,
                            sizeof(zchg_strand_signal_t));
    store->index     = (zchg_store_record_t **)calloc(index_cap_hint,
                            sizeof(zchg_store_record_t *));
    store->_wbuf     = calloc(strand_count, sizeof(_strand_wbuf_t));

    if (!store->strand_fd || !store->strands ||
        !store->index     || !store->_wbuf) {
        fprintf(stderr, "[HDGL-sql] OOM allocating store structures\n");
        goto fail;
    }

    /* Initialise strand signal metadata */
    for (uint32_t s = 0; s < strand_count; s++) {
        store->strand_fd[s] = -1;
        store->strands[s].strand_id = s;
        if (s < 8)
            strncpy(store->strands[s].strand_name, _STRAND_NAMES_8[s], 31);
        else
            snprintf(store->strands[s].strand_name, 32, "Strand%u", s);
    }

    /* Create store directory if needed */
    mkdir(store_dir, 0755);

    /* Open/create strand files */
    for (uint32_t s = 0; s < strand_count; s++) {
        char path[768];
        _strand_path(path, sizeof(path), store_dir, s);
        int fd = open(path, O_RDWR | O_CREAT, 0644);
        if (fd < 0) {
            fprintf(stderr, "[HDGL-sql] Cannot open strand file %s: %s\n",
                    path, strerror(errno));
            goto fail;
        }
        store->strand_fd[s] = fd;
    }

    /* One sign per statement (only when a secret is set) */
    if (cluster_secret && secret_len > 0) {
        _seal_t *se = calloc(1, sizeof *se);
        if (!se) goto fail;
        store->_seal = se;
        se->fd = -1;
        se->st = calloc(strand_count, sizeof(_sstrand_t));
        se->vlen = calloc(strand_count, sizeof(uint64_t));
        if (!se->st || !se->vlen) goto fail;
        char path[768];
        snprintf(path, sizeof path, "%s/signs.hdgl", store_dir);
        se->fd = open(path, O_RDWR | O_CREAT, 0644);
        if (se->fd < 0) {
            fprintf(stderr, "[HDGL-sql] Cannot open sign file %s: %s\n", path, strerror(errno));
            goto fail;
        }
        for (uint32_t r = 0; r < 3; r++) _l4_key(se->key[r], cluster_secret, secret_len, r + 1);
        se->on = 1;
    }

    /* Boot: check every statement's sign, load the lattice */
    if (_boot(store) != 0) goto fail;
    if (store->_seal && ((_seal_t *)store->_seal)->bad)
        fprintf(stderr, "[HDGL-sql] %s does not match its signs (wrong secret or altered bytes): "
                "nothing loaded, writes refused\n", store_dir);

    /* Boot summary (set HDGL_QUIET=1 to silence) */
    if (zchg_store_quiet || getenv("HDGL_QUIET")) return 0;
    fprintf(stderr, "[HDGL-sql] Lattice store: %s  strands=%u  index_cap=%u",
            store_dir, strand_count, store->index_cap);
    if (shard_count > 1)
        fprintf(stderr, "  shard=%u/%u", shard_id, shard_count);
    fprintf(stderr, "\n[HDGL-sql] Strand lattice:");
    for (uint32_t s = 0; s < strand_count; s++) {
        fprintf(stderr, " %s(%llu|w=%.3f)",
                store->strands[s].strand_name,
                (unsigned long long)store->strands[s].record_count,
                store->strands[s].authority_w);
    }
    fprintf(stderr, "\n");

    return 0;

fail:
    if (store->strand_fd)
        for (uint32_t s = 0; s < strand_count; s++) if (store->strand_fd[s] > 0) close(store->strand_fd[s]);
    _seal_free(store);
    free(store->strand_fd); store->strand_fd = NULL;
    free(store->strands);   store->strands   = NULL;
    free(store->index);     store->index     = NULL;
    free(store->_wbuf);     store->_wbuf     = NULL;
    return -1;
}

/* ============================================================================
 * zchg_store_open  (v0.1-compatible wrapper)
 * ============================================================================ */

int zchg_store_open(zchg_store_t *store,
                    const char   *store_dir,
                    const char   *cluster_secret,
                    size_t        secret_len)
{
    return zchg_store_open_ex(store, store_dir, cluster_secret, secret_len,
                               0, 0, 0, 1);
}

/* ============================================================================
 * zchg_store_close
 * ============================================================================ */

void zchg_store_close(zchg_store_t *store) {
    if (!store) return;

    _strand_wbuf_t *wbuf = (_strand_wbuf_t *)store->_wbuf;

    if (wbuf && store->strand_fd) {
        _flush_all(store);
        for (uint32_t s = 0; s < store->strand_count; s++) {
            if (wbuf[s].data) { free(wbuf[s].data); wbuf[s].data = NULL; }
            if (store->strand_fd[s] > 0) {
                close(store->strand_fd[s]);
                store->strand_fd[s] = -1;
            }
        }
    }

    if (store->index) {
        for (uint32_t i = 0; i < store->index_cap; i++) {
            if (store->index[i]) {
                free(store->index[i]->payload);
                free(store->index[i]->key);
                free(store->index[i]->_cols);
                store->index[i] = NULL;
            }
        }
        free(store->index);
        store->index = NULL;
    }
    _rec_slabs_free(store);

    _seal_free(store);
    if (store->_types) {
        _type_list_t *tl = (_type_list_t *)store->_types;
        for (uint32_t i = 0; i < store->_ntypes; i++) { free(tl[i].recs); free(tl[i].log); }
        free(store->_types);
        store->_types = NULL; store->_ntypes = store->_types_cap = 0;
    }
    free(store->strand_fd); store->strand_fd = NULL;
    free(store->strands);   store->strands   = NULL;
    free(store->_wbuf);     store->_wbuf     = NULL;
    store->index_cap  = 0;
    store->index_used = 0;
}

/* ============================================================================
 * zchg_store_flush
 * ============================================================================ */

int zchg_store_flush(zchg_store_t *store) {
    if (!store || !store->_wbuf) return -1;
    return _flush_all(store);
}

/* ============================================================================
 * zchg_store_put
 * ============================================================================ */

static int _put_frame_phi(zchg_store_t *store, const char *key, uint64_t phi_addr, int have_phi,
                          const char *record_type, const char *lattice_ref, int tomb,
                          const char *payload, size_t payload_len, int own);

static int _put_frame(zchg_store_t *store, const char *key, const char *record_type,
                      const char *lattice_ref, int tomb,
                      const char *payload, size_t payload_len)
{
    return _put_frame_phi(store, key, 0, 0, record_type, lattice_ref, tomb, payload, payload_len, 0);
}

int zchg_store_put_phi(zchg_store_t *store, const char *key, uint64_t phi_addr,
                       const char *record_type, const char *lattice_ref,
                       const char *payload, size_t payload_len)
{
    if (!payload) return ZCHG_ERR;
    return _put_frame_phi(store, key, phi_addr, 1, record_type, lattice_ref, 0, payload, payload_len, 0);
}

int zchg_store_put_phi_own(zchg_store_t *store, char *key, uint64_t phi_addr,
                           const char *record_type, const char *lattice_ref,
                           char *payload, size_t payload_len)
{
    if (!payload || !key) { free(key); free(payload); return ZCHG_ERR; }
    return _put_frame_phi(store, key, phi_addr, 1, record_type, lattice_ref, 0, payload, payload_len, 1);
}

static int _put_frame_phi(zchg_store_t *store, const char *key, uint64_t phi_addr, int have_phi,
                          const char *record_type, const char *lattice_ref, int tomb,
                          const char *payload, size_t payload_len, int own)
{
    /* own: key and payload are malloc'd, NUL-terminated, and become the
     * record's own copies (freed here on any failure) */
#define _PF_FAIL(code) do { if (own) { free((char *)key); free((char *)payload); } return (code); } while (0)
    if (!store || !key) _PF_FAIL(ZCHG_ERR);
    if (!payload) { payload = ""; payload_len = 0; }

    /* Shard check */
    if (store->shard_count > 1) {
        uint32_t target = zchg_store_shard_of(key, store->shard_count);
        if (target != store->shard_id) _PF_FAIL(ZCHG_ERR_WRONG_SHARD);
    }

    if (!have_phi) phi_addr = zchg_compute_phi_tau(key, strlen(key));
    uint32_t strand   = _strand_of(phi_addr, store->strand_count);
    _strand_wbuf_t *wbuf = &((_strand_wbuf_t *)store->_wbuf)[strand];
    if (store->_seal && ((_seal_t *)store->_seal)->bad) _PF_FAIL(ZCHG_ERR_SEAL);

    /* EMA continuation from existing record */
    zchg_store_record_t *existing =
        _index_find(store->index, store->index_cap, phi_addr);
    if (tomb && (!existing || existing->deleted)) _PF_FAIL(ZCHG_ERR_NOT_FOUND);
    double prev_w = existing ? existing->authority_w : 0.0;
    double new_w  = prev_w < 0.001
                    ? 1.0
                    : ZCHG_STORE_EMA_ALPHA * 1.0
                      + (1.0 - ZCHG_STORE_EMA_ALPHA) * prev_w;
    if (tomb) { record_type = existing->record_type; lattice_ref = existing->lattice_ref; }

    /* Encoded size: [type_len|flags][type][ref_len][ref][key_len:2][key][json] */
    size_t type_len = record_type ? strnlen(record_type, ZCHG_STORE_TYPE_MAX) : 0;
    size_t ref_len  = lattice_ref ? strnlen(lattice_ref, 16) : 0;
    size_t key_len  = strnlen(key, ZCHG_STORE_KEY_MAX);
    size_t enc_len  = 1 + type_len + 1 + ref_len + 2 + key_len + payload_len;
    uint8_t *at = _wbuf_reserve(store, strand, sizeof(_sframe_hdr_t) + enc_len);
    if (!at) _PF_FAIL(ZCHG_ERR);
    uint8_t *enc = at + sizeof(_sframe_hdr_t), *q = enc;
    *q++ = (uint8_t)(type_len | 0x80 | (tomb ? 0x40 : 0));
    if (type_len) { memcpy(q, record_type, type_len); q += type_len; }
    *q++ = (uint8_t)ref_len;
    if (ref_len) { memcpy(q, lattice_ref, ref_len); q += ref_len; }
    *q++ = (uint8_t)(key_len & 0xFF); *q++ = (uint8_t)(key_len >> 8);
    memcpy(q, key, key_len); q += key_len;
    if (payload_len) memcpy(q, payload, payload_len);

    /* the compact frame: no signature of its own (each statement is signed as a whole) */
    _sframe_hdr_t h;
    h.version     = _SF_VER;
    h.type        = ZCHG_FRAME_STORE;
    h.reserved    = _W_TO_FP(new_w);
    h.addr_lo     = _ADDR_LO(phi_addr);
    h.addr_hi     = _ADDR_HI(phi_addr);
    h.payload_len = (uint32_t)enc_len;
    if (store->batch == 0) h.timestamp = _now_ms();
    else { if (!store->_stmt_ts) store->_stmt_ts = _now_ms(); h.timestamp = store->_stmt_ts; }   /* one time per statement */
    memcpy(at, &h, sizeof h);

    int rc;
    if (store->batch == 0 && wbuf->count >= WBUF_FLUSH_COUNT) {   /* outside a batch every put is its own statement */
        if (_wbuf_flush(store, strand) != 0 || _seal_write(store) != 0) _PF_FAIL(ZCHG_ERR);
    }

    char *kcopy, *jcopy;
    if (own) { kcopy = (char *)key; jcopy = (char *)payload; }
    else {
        kcopy = strdup(key);
        jcopy = (char *)malloc(payload_len + 1);
        if (!kcopy || !jcopy) { free(kcopy); free(jcopy); return ZCHG_ERR; }
        if (payload_len) memcpy(jcopy, payload, payload_len);
        jcopy[payload_len] = '\0';
    }

    char tbuf[ZCHG_STORE_TYPE_MAX + 1] = {0}, rbuf[ZCHG_STORE_REF_LEN] = {0};
    if (record_type) memcpy(tbuf, record_type, strnlen(record_type, ZCHG_STORE_TYPE_MAX));
    if (lattice_ref) memcpy(rbuf, lattice_ref, strnlen(lattice_ref, 16));
    rc = _index_apply(store, strand, phi_addr, tbuf, rbuf, kcopy, tomb,
                      jcopy, payload_len, h.timestamp, new_w, 0);
    if (rc != ZCHG_OK) return rc;

    zchg_strand_signal_t *sig = &store->strands[strand];
    sig->authority_w = ZCHG_STORE_EMA_ALPHA * 1.0
                       + (1.0 - ZCHG_STORE_EMA_ALPHA) * sig->authority_w;
    sig->frame_count++;
    store->total_puts++;
    return ZCHG_OK;
#undef _PF_FAIL
}

int zchg_store_put(zchg_store_t *store,
                   const char   *key,
                   const char   *record_type,
                   const char   *lattice_ref,
                   const char   *payload,
                   size_t        payload_len)
{
    if (!payload) return ZCHG_ERR;
    return _put_frame(store, key, record_type, lattice_ref, 0, payload, payload_len);
}

int zchg_store_delete(zchg_store_t *store, const char *key) {
    return _put_frame(store, key, NULL, NULL, 1, "", 0);
}

/* ============================================================================
 * zchg_store_get / zchg_store_get_by_addr
 * ============================================================================ */

zchg_store_record_t* zchg_store_get(zchg_store_t *store, const char *key) {
    if (!store || !key) return NULL;
    uint64_t phi_addr = zchg_compute_phi_tau(key, strlen(key));
    store->total_gets++;
    zchg_store_record_t *r = _index_find(store->index, store->index_cap, phi_addr);
    return (r && !r->deleted) ? r : NULL;
}

zchg_store_record_t* zchg_store_get_by_addr(zchg_store_t *store, uint64_t phi_addr) {
    if (!store) return NULL;
    store->total_gets++;
    zchg_store_record_t *r = _index_find(store->index, store->index_cap, phi_addr);
    return (r && !r->deleted) ? r : NULL;
}

/* ============================================================================
 * zchg_store_phi_addr / zchg_store_shard_of
 * ============================================================================ */

uint64_t zchg_store_phi_addr(const char *key) {
    if (!key) return 0;
    return zchg_compute_phi_tau(key, strlen(key));
}

/* ============================================================================
 * Scan helpers
 * ============================================================================ */

int zchg_store_scan(zchg_store_t *store,
                    void (*cb)(zchg_store_record_t *, void *),
                    void *user)
{
    if (!store || !cb) return -1;
    for (uint32_t i = 0; i < store->index_cap; i++) {
        if (store->index[i] && !store->index[i]->deleted) cb(store->index[i], user);
    }
    return 0;
}

int zchg_store_scan_type(zchg_store_t *store,
                          const char *record_type,
                          void (*cb)(zchg_store_record_t *, void *),
                          void *user)
{
    if (!store || !cb || !record_type) return -1;
    zchg_store_record_t **rows;
    size_t n = zchg_store_type_rows(store, record_type, &rows);
    for (size_t i = 0; i < n; i++)
        if (!rows[i]->deleted) cb(rows[i], user);
    return 0;
}

int zchg_store_scan_ref(zchg_store_t *store,
                         uint64_t      parent_phi_addr,
                         void (*cb)(zchg_store_record_t *, void *),
                         void *user)
{
    if (!store || !cb) return -1;
    char ref_hex[17];
    snprintf(ref_hex, sizeof(ref_hex), "%016llx",
             (unsigned long long)parent_phi_addr);
    for (uint32_t i = 0; i < store->index_cap; i++) {
        if (store->index[i] && !store->index[i]->deleted &&
            strncmp(store->index[i]->lattice_ref, ref_hex, 16) == 0) {
            cb(store->index[i], user);
        }
    }
    return 0;
}

/* ============================================================================
 * Strand signal accessors
 * ============================================================================ */

void zchg_store_strand_signals(zchg_store_t *store, zchg_strand_signal_t out[8]) {
    if (!store || !out) return;
    uint32_t n = store->strand_count < 8 ? store->strand_count : 8;
    memcpy(out, store->strands, n * sizeof(zchg_strand_signal_t));
    /* Zero any remainder if strand_count < 8 */
    if (n < 8)
        memset(out + n, 0, (8 - n) * sizeof(zchg_strand_signal_t));
}

int zchg_store_strand_signals_n(zchg_store_t        *store,
                                 zchg_strand_signal_t *out,
                                 uint32_t             *out_count)
{
    if (!store || !out || !out_count) return -1;
    memcpy(out, store->strands, store->strand_count * sizeof(zchg_strand_signal_t));
    *out_count = store->strand_count;
    return 0;
}


/* ============================================================================
 * zchg_store_frames — on-disk history walk (v0.3)
 * ============================================================================ */

int zchg_store_frames(zchg_store_t *store, uint64_t phi_filter, const char *type_filter,
                      void (*cb)(zchg_store_record_t *, void *), void *user)
{
    if (!store || !cb) return -1;
    zchg_store_flush(store);
    uint32_t s0 = 0, s1 = store->strand_count;
    if (phi_filter) { s0 = _strand_of(phi_filter, store->strand_count); s1 = s0 + 1; }
    if (store->_seal && ((_seal_t *)store->_seal)->bad) return -1;
    for (uint32_t s = s0; s < s1; s++) {
        size_t len;
        uint8_t *buf = _read_all(store->strand_fd[s], &len);
        if (!buf) return -1;
        size_t off = 0; _fr_t f;
        while (_next_frame(buf, len, &off, &f)) {
            if (f.type != ZCHG_FRAME_STORE || f.payload_len == 0) continue;
            uint64_t phi = _ADDR_JOIN(f.addr_lo, f.addr_hi);
            if (phi_filter && phi != phi_filter) continue;
            zchg_store_record_t r; memset(&r, 0, sizeof r);
            int tomb = 0;
            if (_decode_payload(f.payload, f.payload_len, r.record_type, r.lattice_ref,
                                &r.key, &tomb, &r.payload, &r.payload_len) != 0) continue;
            if (!type_filter || strncmp(r.record_type, type_filter, ZCHG_STORE_TYPE_MAX) == 0) {
                r.phi_addr = phi; r.strand_id = s; r.deleted = (uint8_t)tomb;
                r.authority_w = _FP_TO_W(f.reserved); r.last_ts = f.timestamp;
                cb(&r, user);
            }
            free(r.key); free(r.payload);
        }
        free(buf);
    }
    return 0;
}

/* the sign one statement gets for writing `n` bytes at the start of strand
 * 0 as statement 1 of a new store: the same code path, for tests and benches */
struct zchg_sign_key { hdgl_sub_t k[3][4]; };
zchg_sign_key_t *zchg_sign_key_new(const char *secret, size_t secret_len) {
    zchg_sign_key_t *K = malloc(sizeof *K);
    if (K) for (uint32_t r = 0; r < 3; r++) _l4_key(K->k[r], secret, secret_len, r + 1);
    return K;
}
void zchg_sign_key_free(zchg_sign_key_t *K) { free(K); }
void zchg_sign_with(const zchg_sign_key_t *K, const void *msg, size_t n, uint8_t out[32]) {
    _sstrand_t x; uint8_t sd[32], body[32], prev[32] = { 0 };
    _sstrand_begin((const hdgl_sub_t (*)[4])K->k, &x, 0, 0);
    _l4_feed(&x.l, (const uint8_t *)msg, n);
    _l4_final(&x.l, sd);
    _put64(body, 1); _put32(body + 8, 1); _put32(body + 12, 0); _put64(body + 16, 0); _put64(body + 24, (uint64_t)n);
    _sign_of((const hdgl_sub_t (*)[4])K->k, prev, body, 1, (const uint8_t (*)[32])&sd, out);
}
void zchg_sign_statement(const char *secret, size_t secret_len, const void *msg, size_t n, uint8_t out[32]) {
    zchg_sign_key_t K;
    for (uint32_t r = 0; r < 3; r++) _l4_key(K.k[r], secret, secret_len, r + 1);
    zchg_sign_with(&K, msg, n, out);
}

int zchg_store_seal_state(const zchg_store_t *store) {
    if (!store || !store->_seal) return 0;
    return ((const _seal_t *)store->_seal)->bad ? -1 : 1;
}

void zchg_store_batch_begin(zchg_store_t *store) { if (store) { if (!store->batch) store->_stmt_ts = 0; store->batch++; } }

int zchg_store_batch_end(zchg_store_t *store) {
    if (!store || store->batch == 0) return -1;
    if (--store->batch == 0) return zchg_store_flush(store);
    return 0;
}
