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
#include <time.h>
#include "hdgl_port.h"
#include <stdatomic.h>

/* v0.6 (Spiral8): tiering, snapshot and epoch code is at the end of the file */
static void _retire(zchg_store_t *store, void *p);
static void _ep_publish_index(zchg_store_t *store);
static void _ep_wbegin(zchg_store_t *store);
static void _ep_wend(zchg_store_t *store);
static void _ep_wlock(zchg_store_t *store);
static void _ep_wunlock(zchg_store_t *store);
static void _tier_wrote(zchg_store_t *store, uint32_t s, const uint8_t *p, size_t n);
static void _tier_drop_body(zchg_store_t *store, zchg_store_record_t *r);
static void _tier_add_hot(zchg_store_t *store, size_t n);
static void _tier_after_boot(zchg_store_t *store, uint8_t **buf, const size_t *len);
static uint64_t _tier_slen(zchg_store_t *store, uint32_t s);
static int _check_blocks(zchg_store_t *store, uint32_t s, const uint8_t *buf, size_t len);
static void _stmt_end(zchg_store_t *store);
static int  _boot_fast(zchg_store_t *store);
static int  _tier_init(zchg_store_t *store);
static void _tier_free(zchg_store_t *store);
static void _close_checkpoint(zchg_store_t *store);
static void _epoch_free(zchg_store_t *store);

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
 * One sign per statement (v0.4). Frames carry no signature of their own:
 * every statement is signed as a whole, over exactly the bytes it wrote,
 * chained to the statement before it (see "one sign per statement" below).
 * A store whose frames carry their own signature (v0.2 carried over with
 * hdgl_resign) is checked once on open and signed as one statement if it
 * passes.
 * ------------------------------------------------------------------------- */
#define _SF_VER        4                    /* sealed frame: compact header, no signature field */
typedef struct __attribute__((packed)) {
    uint8_t  version, type;
    uint32_t reserved;                      /* authority (fixed point) */
    uint32_t addr_lo, addr_hi;              /* phi address */
    uint32_t payload_len;
    uint64_t timestamp;
} _sframe_hdr_t;                            /* 26 bytes */

/* ---- one sign per statement ------------------------------------------------
 * Every statement gets its own sign: 20 bytes over exactly the bytes it wrote,
 * chained to the sign of the statement before it, kept in signs.hdgl (append
 * only). Built from the Z[phi] ladder mod 2^64 alone, no multiply (hdgl_phimix.h:
 * SCALE_PHI, FOLD = add-rotate-xor, the key pair):
 *
 *   strand chain  each strand the statement wrote: a ring pair started from
 *                 (k0, k1, strand), takes where its bytes start (8 bytes),
 *                 then the bytes as they are written, one step per 4-byte
 *                 word; finalized with their length into (d0, d1)
 *   seal          two coupled ring pairs started from (k0, k1, statement
 *                 number) take the previous sign and k, then each strand's
 *                 (d0, d1, length, index); the Even-Mansour key sandwich;
 *                 the 20 bytes out are the sign
 *
 * signs.hdgl: "HDGLSIGN", u32 version 3, u32 strands, then one record per
 * statement: u64 number | u32 k | k x (u32 strand, u64 start, u64 length) |
 * sign[20] | whole[8]. "whole" is the same mix under the empty secret over the
 * record's other bytes: it tells a record torn by a crash (the last one: an
 * unfinished statement, cut off) from a whole record that does not match
 * (nothing loads).
 * ------------------------------------------------------------------------- */
#define _SG_MAGIC  "HDGLSIGN"
#define _SG_VER    3                        /* 3: the multiply-free Z[phi] mix */
#define _SG_HDR    16
#define _SG_SIGN   20

typedef struct {
    hdgl_phimix_chain_t c;                  /* this statement's bytes of the strand */
    uint64_t  start;                        /* where they start */
    uint64_t  len;                          /* how many */
    int       on;                           /* the statement wrote this strand */
} _sstrand_t;

typedef struct {
    _sstrand_t *st;                         /* one per strand */
    uint64_t   *vlen;                       /* bytes of each strand signed or being signed */
    uint64_t    stmt;                       /* number of the last statement signed */
    uint8_t     prev[_SG_SIGN];             /* its sign */
    uint64_t    flen;                       /* bytes of signs.hdgl in use */
    uint64_t    last_off;                   /* v0.6: where the last statement's record starts */
    int         fd;                         /* signs.hdgl */
    int         on;                         /* signing in use (a secret is set) */
    int         bad;                        /* the database did not verify: writes refused */
    int         dirty;                      /* bytes written since the last sign */
    hdgl_phimix_key_t key;                  /* (k0, k1) from the secret, made once */
    hdgl_phimix_key_t open;                 /* (k0, k1) from the empty secret: the whole check */
} _seal_t;

static void _put64(uint8_t *p, uint64_t v) { for (int k = 0; k < 8; k++) p[k] = (uint8_t)(v >> (8 * k)); }
static void _put32(uint8_t *p, uint32_t v) { for (int k = 0; k < 4; k++) p[k] = (uint8_t)(v >> (8 * k)); }
static uint64_t _get64(const uint8_t *p) { uint64_t v = 0; for (int k = 7; k >= 0; k--) v = v << 8 | p[k]; return v; }
static uint32_t _get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* the strand chain of strand s, from byte `start` */
static void _sstrand_begin(const hdgl_phimix_key_t *K, _sstrand_t *x, uint32_t s, uint64_t start) {
    uint8_t b[8];
    _put64(b, start);
    hdgl_phimix_chain_init(&x->c, K, s);
    hdgl_phimix_chain_feed(&x->c, K, b, 8);
    x->start = start; x->len = 0; x->on = 1;
}
static void _sstrand_feed(const hdgl_phimix_key_t *K, _sstrand_t *x, const uint8_t *p, size_t n) {
    hdgl_phimix_chain_feed(&x->c, K, p, n);
    x->len += n;
}
static void _sstrand_final(const hdgl_phimix_key_t *K, const _sstrand_t *x, uint64_t d[2]) {
    hdgl_phimix_chain_final(&x->c, K, x->len, d);
}

/* a statement's sign from its record body (number, k, entries) and its strands' (d0, d1) */
static void _sign_of(const hdgl_phimix_key_t *K, const uint8_t prev[_SG_SIGN], const uint8_t *body, uint32_t k,
                     const uint64_t (*d)[2], uint8_t out[_SG_SIGN]) {
    hdgl_phimix_seal_t S;
    hdgl_phimix_seal_begin(&S, K, _get64(body));
    S.s0 ^= _get64(prev);                                   /* the sign before it, and k */
    S.s1 ^= _get64(prev + 8);
    S.s3 ^= (uint64_t)_get32(prev + 16) | (uint64_t)k << 32;
    hdgl_phimix_seal_rounds(&S, K, 4);
    for (uint32_t i = 0; i < k; i++) hdgl_phimix_seal_strand(&S, K, d[i], _get64(body + 12 + 20 * (size_t)i + 12));
    hdgl_phimix_seal_end(&S, K, out);
}
static size_t _sg_rec_size(uint32_t k) { return 12 + 20 * (size_t)k + _SG_SIGN + 8; }
static void _sg_whole(const hdgl_phimix_key_t *open, const uint8_t *rec, size_t sz, uint8_t out[8]) {
    hdgl_phimix_chain_t c;
    hdgl_phimix_seal_t S;
    uint64_t d[2];
    uint8_t o[20];
    hdgl_phimix_chain_init(&c, open, 0);
    hdgl_phimix_chain_feed(&c, open, rec, sz - 8);
    hdgl_phimix_chain_final(&c, open, sz - 8, d);
    hdgl_phimix_seal_begin(&S, open, 0);
    hdgl_phimix_seal_strand(&S, open, d, sz - 8);
    hdgl_phimix_seal_end(&S, open, o);
    memcpy(out, o, 8);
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
    uint64_t (*d)[2] = malloc(sizeof(*d) * (size_t)k);
    if (!rec || !d) { free(rec); free(d); return -1; }
    uint8_t *r = rec + _SG_HDR;
    _put64(r, se->stmt + 1); _put32(r + 8, k);
    uint32_t i = 0;
    for (uint32_t s = 0; s < n; s++) {
        _sstrand_t *x = &se->st[s];
        if (!x->on) continue;
        uint8_t *e = r + 12 + 20 * (size_t)i;
        _put32(e, s); _put64(e + 4, x->start); _put64(e + 12, x->len);
        _sstrand_final(&se->key, x, d[i]);
        x->on = 0; i++;
    }
    uint8_t sign[_SG_SIGN];
    _sign_of(&se->key, se->prev, r, k, (const uint64_t (*)[2])d, sign);
    memcpy(r + sz - 8 - _SG_SIGN, sign, _SG_SIGN);
    _sg_whole(&se->open, r, sz, r + sz - 8);
    uint8_t *w = r; size_t wn = sz; off_t at = (off_t)se->flen;
    if (se->flen == 0) {                                         /* the file's header first */
        memcpy(rec, _SG_MAGIC, 8); _put32(rec + 8, _SG_VER); _put32(rec + 12, n);
        w = rec; wn = sz + _SG_HDR; at = 0;
    }
    ssize_t got = pwrite(se->fd, w, wn, at);
    free(rec); free(d);
    if (got != (ssize_t)wn) return -1;
    se->flen = (uint64_t)at + wn;
    se->last_off = se->flen - sz;
    se->stmt++;
    memcpy(se->prev, sign, _SG_SIGN);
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
    if (!x->on) _sstrand_begin(&se->key, x, s, se->vlen[s]);
    _sstrand_feed(&se->key, x, p, n);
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
    if (ok == 0) _tier_wrote(store, s, wb->data, wb->len);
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

    zchg_store_record_t **old = store->index;
    store->index     = new_index;
    store->index_cap = new_cap;
    _ep_publish_index(store);                   /* readers move to the new array; the old one is retired */
    _retire(store, old);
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
    size_t                ncold;    /* v0.6: live rows whose body is in S- */
} _type_list_t;
static void _prefetch(zchg_store_t *store, _type_list_t *tl);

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
                        int ema_on_existing, uint64_t foff, uint32_t flen)
{
    if (_index_maybe_rehash(store) != ZCHG_OK) { free(key); free(json); return ZCHG_ERR_INDEX_OOM; }
    zchg_store_record_t **slot = _index_slot(store->index, store->index_cap, phi_addr);
    if (!slot) { free(key); free(json); return ZCHG_ERR; }

    zchg_store_record_t *r = *slot;
    int was_new = (r == NULL), fresh = 0;
    char new_type[ZCHG_STORE_TYPE_MAX + 1] = {0};
    if (type) memcpy(new_type, type, strnlen(type, ZCHG_STORE_TYPE_MAX));
    _ep_wbegin(store);                            /* readers of a shared store see the change as one */
    if (r && strncmp(r->record_type, new_type, ZCHG_STORE_TYPE_MAX) != 0) _type_remove(store, r);
    else if (r) was_new = -1;                     /* same type: already listed */
    if (r == NULL) {
        r = _rec_alloc(store);
        if (!r) { _ep_wend(store); free(key); free(json); return ZCHG_ERR; }
        r->phi_addr  = phi_addr;
        r->strand_id = strand;
        r->deleted   = 1;               /* counted live below */
        fresh = 1;                      /* goes into its slot once it is whole */
        store->index_used++;
    } else if (ema_on_existing) {
        authority = ZCHG_STORE_EMA_ALPHA * 1.0
                    + (1.0 - ZCHG_STORE_EMA_ALPHA) * r->authority_w;
    }

    if (r->deleted && !tomb) store->strands[strand].record_count++;
    if (!r->deleted && tomb && store->strands[strand].record_count)
        store->strands[strand].record_count--;
    _tier_drop_body(store, r);                    /* the old body and column cache */
    __atomic_store_n(&r->deleted, (uint8_t)(tomb ? 1 : 0), __ATOMIC_RELAXED);

    if (key) { free(r->key); r->key = key; }   /* a v0.2 frame keeps any key we had */
    memset(r->record_type, 0, sizeof(r->record_type));
    memset(r->lattice_ref, 0, sizeof(r->lattice_ref));
    if (type) memcpy(r->record_type, type, strnlen(type, ZCHG_STORE_TYPE_MAX));
    if (ref)  memcpy(r->lattice_ref, ref, strnlen(ref, 16));
    r->authority_w = authority;
    __atomic_store_n(&r->payload_len, json_len, __ATOMIC_RELAXED);
    __atomic_store_n(&r->payload, json, __ATOMIC_RELAXED);
    r->last_ts     = ts;
    r->frame_off   = foff;
    r->frame_len   = flen;
    r->echo_w      = (float)authority;
    __atomic_store_n(&r->tier, (uint8_t)ZCHG_TIER_HOT, __ATOMIC_RELAXED);
    _tier_add_hot(store, json_len);
    if (fresh) __atomic_store_n(slot, r, __ATOMIC_RELEASE);
    int rc = ZCHG_OK;
    if (was_new != -1) { if (_type_add(store, r) != 0) rc = ZCHG_ERR; }
    else { _type_list_t *t = _type_list(store, r->record_type, 0); if (t) _type_note(t, r); }
    _ep_wend(store);
    return rc;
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

/* load `len` bytes of a strand (they start at byte `base` of the file) into the index */
static void _load_strand(zchg_store_t *store, uint32_t strand_id, const uint8_t *buf, size_t len, uint64_t base) {
    size_t off = 0, at = 0;
    _fr_t f;
    uint64_t frame_count = 0;
    while ((at = off), _next_frame(buf, len, &off, &f)) {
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
                     rec_tomb, rec_json, rec_json_len, f.timestamp, _FP_TO_W(f.reserved), 1,
                     base + at, (uint32_t)(off - at));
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

/* walk signs.hdgl records from `off` of f (f starts at byte fbase of the
 * file) against the strand bytes in buf[s] (which start at byte base[s] of
 * strand s, len[s] of them), from the state in the seal (stmt, prev, vlen).
 * 1: every whole record matches; *end = where the walk stopped (a torn last
 * record is left out); 0: something does not */
static int _signs_walk(zchg_store_t *store, const uint8_t *f, size_t fl, size_t off, uint64_t fbase,
                       uint8_t **buf, const uint64_t *base, size_t *len, size_t *end) {
    _seal_t *se = (_seal_t *)store->_seal;
    uint32_t n = store->strand_count;
    uint64_t (*d)[2] = malloc(sizeof(*d) * (size_t)n);
    *end = off;
    if (!d) return 0;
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
        _sg_whole(&se->open, r, sz, w);
        if (memcmp(w, r + sz - 8, 8) != 0) { if (off + sz < fl) ok = 0; break; }   /* only the last may be torn */
        if (_get64(r) != se->stmt + 1) { ok = 0; break; }
        uint32_t last = 0;
        for (uint32_t i = 0; i < k && ok; i++) {
            const uint8_t *e = r + 12 + 20 * (size_t)i;
            uint32_t s = _get32(e);
            uint64_t start = _get64(e + 4), l = _get64(e + 12);
            if (s >= n || (i && s <= last) || start != se->vlen[s] || l == 0 || start < base[s] ||
                start + l > base[s] + len[s] || start + l < start) { ok = 0; break; }
            last = s;
            _sstrand_t x;
            _sstrand_begin(&se->key, &x, s, start);
            _sstrand_feed(&se->key, &x, buf[s] + (start - base[s]), (size_t)l);
            _sstrand_final(&se->key, &x, d[i]);
        }
        if (!ok) break;
        uint8_t sign[_SG_SIGN], dd = 0;
        _sign_of(&se->key, se->prev, r, k, (const uint64_t (*)[2])d, sign);
        for (int i = 0; i < _SG_SIGN; i++) dd |= sign[i] ^ r[sz - 8 - _SG_SIGN + i];   /* constant time */
        if (dd) { ok = 0; break; }
        for (uint32_t i = 0; i < k; i++) {
            const uint8_t *e = r + 12 + 20 * (size_t)i;
            se->vlen[_get32(e)] = _get64(e + 4) + _get64(e + 12);
        }
        se->stmt++; memcpy(se->prev, sign, _SG_SIGN);
        se->last_off = fbase + off;
        off += sz;
    }
    free(d);
    *end = off;
    return ok;
}

/* check signs.hdgl record by record against the strands.
 * 1: every whole record matches (vlen = the signed lengths, *flen = the bytes
 * of the file in use; a torn last record is left out); 0: something does not */
static int _signs_check(zchg_store_t *store, const uint8_t *f, size_t fl, uint8_t **buf, size_t *len) {
    _seal_t *se = (_seal_t *)store->_seal;
    uint32_t n = store->strand_count;
    for (uint32_t s = 0; s < n; s++) se->vlen[s] = 0;
    se->stmt = 0; memset(se->prev, 0, _SG_SIGN); se->flen = 0; se->last_off = 0;
    if (fl < _SG_HDR) return 0;
    if (memcmp(f, _SG_MAGIC, 8) != 0 || _get32(f + 8) != _SG_VER || _get32(f + 12) != n) return 0;
    uint64_t *zero = calloc(n, sizeof *zero);
    if (!zero) return 0;
    size_t end = _SG_HDR;
    int ok = _signs_walk(store, f, fl, _SG_HDR, 0, buf, zero, len, &end);
    free(zero);
    se->flen = end;
    return ok;
}

/* Boot: read every strand, check every statement's sign, load.
 *   no secret            - load every frame, no checks, no signs
 *   signs match          - cut off any unsigned tail (an unfinished statement), load
 *   no signed statement yet:
 *     legacy frames only   - frames that carry their own signature (hdgl_resign):
 *                            check each once; if all pass, load it and sign it
 *     new frames only      - the first statement did not finish (signs.hdgl was
 *                            begun): cut off; without signs.hdgl: refuse
 *     nothing              - a new store
 *   otherwise            - load nothing, refuse writes */
static int _boot(zchg_store_t *store) {
    if (_boot_fast(store)) return 0;               /* v0.6: from snap.hdgl, checking only what came after it */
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
        for (uint32_t s = 0; s < n; s++) _load_strand(store, s, buf[s], len[s], 0);
        goto out;
    }
    f = _read_all(se->fd, &fl);
    if (!f) { rc = -1; goto out; }
    int begun = fl >= _SG_HDR, adopt = 0;
    if (begun && !_signs_check(store, f, fl, buf, len)) { se->bad = 1; goto out; }
    if (!begun) { se->stmt = 0; se->flen = 0; memset(se->prev, 0, _SG_SIGN); for (uint32_t s = 0; s < n; s++) se->vlen[s] = 0; }
    if (se->stmt > 0) {
        for (uint32_t s = 0; s < n; s++) len[s] = (size_t)se->vlen[s];
    } else {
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
        _load_strand(store, s, buf[s], len[s], 0);
    }
    se->dirty = 0;
    if (adopt) {                                   /* sign what was there as statement 1 */
        for (uint32_t s = 0; s < n; s++) _sign_take(store, s, buf[s], len[s]);
        if (_seal_write(store) != 0) rc = -1;
    }
out:
    _tier_after_boot(store, buf, len);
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
        int fd = open(path, O_RDWR | O_CREAT | HDGL_O_BINARY, 0644);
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
        se->fd = open(path, O_RDWR | O_CREAT | HDGL_O_BINARY, 0644);
        if (se->fd < 0) {
            fprintf(stderr, "[HDGL-sql] Cannot open sign file %s: %s\n", path, strerror(errno));
            goto fail;
        }
        hdgl_phimix_key(&se->key, cluster_secret, secret_len);
        hdgl_phimix_key(&se->open, "", 0);
        se->on = 1;
    }

    /* Boot: check every statement's sign, load the lattice */
    if (_tier_init(store) != 0) goto fail;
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
    _tier_free(store);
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
    _close_checkpoint(store);                  /* v0.6: snap.hdgl, when anything changed */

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
    _tier_free(store);
    _epoch_free(store);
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
    int rc = _flush_all(store);
    if (store->batch == 0) _stmt_end(store);
    return rc;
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

static int _put_frame_phi_w(zchg_store_t *store, const char *key, uint64_t phi_addr, int have_phi,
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
    uint64_t foff = _tier_slen(store, strand) + wbuf->len;   /* v0.6: where this frame lands */
    uint32_t flen = (uint32_t)(sizeof(_sframe_hdr_t) + enc_len);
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
                      jcopy, payload_len, h.timestamp, new_w, 0, foff, flen);
    if (rc != ZCHG_OK) return rc;

    zchg_strand_signal_t *sig = &store->strands[strand];
    sig->authority_w = ZCHG_STORE_EMA_ALPHA * 1.0
                       + (1.0 - ZCHG_STORE_EMA_ALPHA) * sig->authority_w;
    sig->frame_count++;
    store->total_puts++;
    if (store->batch == 0) _stmt_end(store);       /* an autocommit put is a statement */
    return ZCHG_OK;
#undef _PF_FAIL
}

static int _put_frame_phi(zchg_store_t *store, const char *key, uint64_t phi_addr, int have_phi,
                          const char *record_type, const char *lattice_ref, int tomb,
                          const char *payload, size_t payload_len, int own)
{
    _ep_wlock(store);                              /* one writer at a time on a shared store */
    int rc = _put_frame_phi_w(store, key, phi_addr, have_phi, record_type, lattice_ref, tomb,
                              payload, payload_len, own);
    _ep_wunlock(store);
    return rc;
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
    if (!r || r->deleted || zchg_store_touch(store, r) != 0) return NULL;
    return r;
}

zchg_store_record_t* zchg_store_get_by_addr(zchg_store_t *store, uint64_t phi_addr) {
    if (!store) return NULL;
    store->total_gets++;
    zchg_store_record_t *r = _index_find(store->index, store->index_cap, phi_addr);
    if (!r || r->deleted || zchg_store_touch(store, r) != 0) return NULL;
    return r;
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
        if (store->index[i] && !store->index[i]->deleted && zchg_store_touch(store, store->index[i]) == 0)
            cb(store->index[i], user);
    }
    return 0;
}

int zchg_store_scan_type(zchg_store_t *store,
                          const char *record_type,
                          void (*cb)(zchg_store_record_t *, void *),
                          void *user)
{
    if (!store || !cb || !record_type) return -1;
    zchg_store_prefetch_type(store, record_type);
    zchg_store_record_t **rows;
    size_t n = zchg_store_type_rows(store, record_type, &rows);
    for (size_t i = 0; i < n; i++)
        if (!rows[i]->deleted && zchg_store_touch(store, rows[i]) == 0) cb(rows[i], user);
    return 0;
}

int zchg_store_scan_type_keys(zchg_store_t *store, const char *record_type,
                              void (*cb)(zchg_store_record_t *, void *), void *user)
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
            strncmp(store->index[i]->lattice_ref, ref_hex, 16) == 0 &&
            zchg_store_touch(store, store->index[i]) == 0) {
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
        if (_check_blocks(store, s, buf, len) != 0) { free(buf); return -1; }   /* v0.6: history bytes a fast open did not reread */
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
struct zchg_sign_key { hdgl_phimix_key_t k; };
zchg_sign_key_t *zchg_sign_key_new(const char *secret, size_t secret_len) {
    zchg_sign_key_t *K = malloc(sizeof *K);
    if (K) hdgl_phimix_key(&K->k, secret, secret_len);
    return K;
}
void zchg_sign_key_free(zchg_sign_key_t *K) { free(K); }
void zchg_sign_with(const zchg_sign_key_t *K, const void *msg, size_t n, uint8_t out[20]) {
    _sstrand_t x; uint64_t d[1][2]; uint8_t body[32], prev[_SG_SIGN] = { 0 };
    _sstrand_begin(&K->k, &x, 0, 0);
    _sstrand_feed(&K->k, &x, (const uint8_t *)msg, n);
    _sstrand_final(&K->k, &x, d[0]);
    _put64(body, 1); _put32(body + 8, 1); _put32(body + 12, 0); _put64(body + 16, 0); _put64(body + 24, (uint64_t)n);
    _sign_of(&K->k, prev, body, 1, (const uint64_t (*)[2])d, out);
}
void zchg_sign_statement(const char *secret, size_t secret_len, const void *msg, size_t n, uint8_t out[20]) {
    zchg_sign_key_t K;
    hdgl_phimix_key(&K.k, secret, secret_len);
    zchg_sign_with(&K, msg, n, out);
}

int zchg_store_seal_state(const zchg_store_t *store) {
    if (!store || !store->_seal) return 0;
    return ((const _seal_t *)store->_seal)->bad ? -1 : 1;
}

void zchg_store_batch_begin(zchg_store_t *store) { if (store) { if (!store->batch) store->_stmt_ts = 0; store->batch++; } }

int zchg_store_batch_end(zchg_store_t *store) {
    if (!store || store->batch == 0) return -1;
    if (--store->batch == 0) return zchg_store_flush(store);   /* flush ends the statement */
    return 0;
}

/* ============================================================================
 * v0.6  S+ / S- tiering (Spiral8)
 * ============================================================================
 * S+ is what sits in memory: a record's JSON body (payload) and the decoded
 * column cache the SQL layer hangs on it. S- is the strand files. Every
 * record remembers where its latest frame starts (frame_off) and how long it
 * is (frame_len), so a record can drop its body to S- and fetch it back with
 * one read of that frame.
 *
 * The record itself (key, type, phi_addr, authority, deleted) always stays in
 * memory: the SQL layer holds record pointers, and lookups and type scans
 * never need the body.
 *
 * ECHO: each record in S+ carries a weight (echo_w), set from its authority
 * when it is written or loaded. When S+ holds more than the budget, a clock
 * hand walks the records and contracts each weight, w <- w / phi; a record
 * whose weight falls under the floor (1/phi^8) goes to S-. A fault-in back to
 * S+ boosts the weight by the store's EMA (w <- 0.3 + 0.7 w). The authority
 * written into frames is never touched by ECHO, so the bytes on disk are the
 * same with or without a budget.
 *
 * Nothing is evicted while a statement runs: ECHO runs when the last
 * statement in flight ends (zchg_store_tier_leave), when an autocommit put
 * ends, and at zchg_store_batch_end / zchg_store_flush. A record pointer the
 * caller got from zchg_store_get keeps its body until then.
 * ------------------------------------------------------------------------- */

#define _INV_PHI   0.6180339887498949       /* w / phi */
#define _ECHO_FLOOR 0.02128623625220997f    /* 1 / phi^8 */

typedef struct { char name[64]; uint8_t *data; size_t len; } _blob_t;

typedef struct {
    uint64_t *slen;                         /* bytes of each strand on disk (frames past this are still buffered) */
    size_t    hot_bytes;                    /* payload bytes of records in S+ */
    size_t    budget;                       /* 0 = no limit */
    float     floor;
    _rec_slab_t *hand; size_t hand_pos;     /* the ECHO clock hand */
    int       hold;                         /* statements in flight (nothing is evicted meanwhile) */
    uint64_t  faults, evictions, steps, cold;
    int       fast;                         /* opened from snap.hdgl */
    uint64_t  snap_stmt;                    /* the statement it was taken at */
    int       dirty;                        /* the next close writes a checkpoint */
    int       snap_on;                      /* HDGL_SNAP=0 turns checkpoints off */
    _blob_t  *in;  size_t nin;              /* named blobs loaded from snap.hdgl */
    _blob_t  *out; size_t nout;             /* blobs for the next checkpoint */
    struct _sdig *dig;                      /* per strand: block marks (see "block marks") */
    hdgl_phimix_key_t dk;                   /* their key: the store's secret */
    int       warned;
} _tier_t;

/* ---- Cassini parity epochs (one writer, many readers) ---------------------
 * The epoch is a Fibonacci pair (A, B) -> (B, A + B). Cassini's identity
 * N = B^2 - AB - A^2 = +-1 holds mod 2^64 and flips sign at every step; the
 * parity of the epoch is the sign of N (0 for +1, 1 for -1). Readers count
 * themselves into the parity they enter under. The writer retires what it
 * replaces (bodies, column caches, old index arrays) instead of freeing it;
 * at the end of a statement it steps the pair (N changes sign), waits for
 * the old parity's readers to leave, and frees what was retired.
 * wseq is odd while a record is being changed: a reader copies a body and
 * takes it only if wseq was even and unchanged around the read.
 * ------------------------------------------------------------------------- */
typedef struct { zchg_store_record_t **slot; uint32_t cap; } _zidx_t;
typedef struct { _Atomic uint64_t n; char pad[56]; } _ep_ctr_t;
typedef struct {
    _Atomic(_zidx_t *) cur;                 /* the index readers use */
    _Atomic uint64_t A, B;                  /* Fibonacci epoch pair */
    _Atomic unsigned par;                   /* sign of N: 0 = +1, 1 = -1 */
    _ep_ctr_t active[2];                    /* readers in each parity */
    _Atomic uint64_t wseq;                  /* odd: a record is being changed */
    atomic_flag wlock;                      /* one writer */
    atomic_flag flock;                      /* record changes (writer, ECHO, a reader's fault-in) */
    void   **ret; size_t nret, cret;        /* retired, freed after the parity flips */
    uint64_t flips;
} _epoch_t;

static inline void _relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}
static inline void _spin_lock(atomic_flag *f) { while (atomic_flag_test_and_set_explicit(f, memory_order_acquire)) _relax(); }
static inline void _spin_unlock(atomic_flag *f) { atomic_flag_clear_explicit(f, memory_order_release); }

/* the sign of N = B^2 - AB - A^2 (mod 2^64) as a parity bit */
static unsigned _cassini_parity(uint64_t a, uint64_t b) {
    uint64_t n = b * b - a * b - a * a;
    return n == 1 ? 0u : 1u;
}

/* record changes: bracket them so readers can tell (shared stores only) */
static inline void _ep_wbegin(zchg_store_t *store) {
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (!e) return;
    _spin_lock(&e->flock);
    atomic_fetch_add_explicit(&e->wseq, 1, memory_order_acq_rel);
}
static inline void _ep_wend(zchg_store_t *store) {
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (!e) return;
    atomic_fetch_add_explicit(&e->wseq, 1, memory_order_release);
    _spin_unlock(&e->flock);
}

/* free now, or once no reader can hold it */
static void _retire(zchg_store_t *store, void *p) {
    if (!p) return;
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (!e) { free(p); return; }
    if (e->nret == e->cret) {
        size_t nc = e->cret ? e->cret * 2 : 256;
        void **n = (void **)realloc(e->ret, sizeof(void *) * nc);
        if (!n) {                           /* no room to defer: wait for readers now */
            while (atomic_load(&e->active[0].n) || atomic_load(&e->active[1].n)) _relax();
            free(p); return;
        }
        e->ret = n; e->cret = nc;
    }
    e->ret[e->nret++] = p;
}

/* step the pair; wait for the readers of the parity just left; free the retired */
static void _ep_turn(zchg_store_t *store) {
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (!e || !e->nret) return;
    unsigned old = atomic_load_explicit(&e->par, memory_order_seq_cst);
    uint64_t a = atomic_load(&e->A), b = atomic_load(&e->B);
    atomic_store(&e->A, b); atomic_store(&e->B, a + b);
    unsigned np = _cassini_parity(b, a + b);              /* N changes sign */
    atomic_store_explicit(&e->par, np, memory_order_seq_cst);
    e->flips++;
    while (atomic_load_explicit(&e->active[old].n, memory_order_seq_cst)) _relax();
    for (size_t i = 0; i < e->nret; i++) free(e->ret[i]);
    e->nret = 0;
}

unsigned zchg_store_read_enter(zchg_store_t *store) {
    _epoch_t *e = store ? (_epoch_t *)store->_epoch : NULL;
    if (!e) return 0;
    for (;;) {
        unsigned p = atomic_load_explicit(&e->par, memory_order_seq_cst);
        atomic_fetch_add_explicit(&e->active[p].n, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&e->par, memory_order_seq_cst) == p) return p;
        atomic_fetch_sub_explicit(&e->active[p].n, 1, memory_order_release);
    }
}
void zchg_store_read_exit(zchg_store_t *store, unsigned parity) {
    _epoch_t *e = store ? (_epoch_t *)store->_epoch : NULL;
    if (e) atomic_fetch_sub_explicit(&e->active[parity & 1].n, 1, memory_order_release);
}

int zchg_store_share(zchg_store_t *store) {
    if (!store) return -1;
    if (store->_epoch) return 0;
    _epoch_t *e = (_epoch_t *)calloc(1, sizeof *e);
    _zidx_t *ix = (_zidx_t *)malloc(sizeof *ix);
    if (!e || !ix) { free(e); free(ix); return -1; }
    ix->slot = store->index; ix->cap = store->index_cap;
    atomic_init(&e->cur, ix);
    atomic_init(&e->A, 0); atomic_init(&e->B, 1);
    atomic_init(&e->par, _cassini_parity(0, 1));
    atomic_init(&e->active[0].n, 0); atomic_init(&e->active[1].n, 0);
    atomic_init(&e->wseq, 0);
    atomic_flag_clear(&e->wlock); atomic_flag_clear(&e->flock);
    store->_epoch = e;
    return 0;
}

void zchg_store_epoch(zchg_store_t *store, uint64_t *a, uint64_t *b, int *parity) {
    _epoch_t *e = store ? (_epoch_t *)store->_epoch : NULL;
    uint64_t A = e ? atomic_load(&e->A) : 0, B = e ? atomic_load(&e->B) : 1;
    if (a) *a = A;
    if (b) *b = B;
    if (parity) *parity = (int)_cassini_parity(A, B);
}

/* the index readers see changes with every rehash */
static void _ep_publish_index(zchg_store_t *store) {
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (!e) return;
    _zidx_t *ix = (_zidx_t *)malloc(sizeof *ix);
    if (!ix) abort();
    ix->slot = store->index; ix->cap = store->index_cap;
    _zidx_t *old = atomic_exchange_explicit(&e->cur, ix, memory_order_acq_rel);
    _retire(store, old);
}

static void _epoch_free(zchg_store_t *store) {
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (!e) return;
    for (size_t i = 0; i < e->nret; i++) free(e->ret[i]);
    free(e->ret);
    free(atomic_load(&e->cur));
    free(e);
    store->_epoch = NULL;
}

/* ---- tier bookkeeping ---------------------------------------------------- */

static _type_list_t *_type_of(zchg_store_t *store, const zchg_store_record_t *r) {
    return _type_list(store, r->record_type, 0);
}
static void _cold_count(zchg_store_t *store, zchg_store_record_t *r, int d) {
    _type_list_t *t = _type_of(store, r);
    if (t) t->ncold = (size_t)((long long)t->ncold + d);
    ((_tier_t *)store->_tier)->cold = (uint64_t)((long long)((_tier_t *)store->_tier)->cold + d);
}

__attribute__((noinline)) static size_t _pread_full(int fd, uint8_t *buf, size_t n, uint64_t off) {
    size_t got = 0;
    while (got < n) {
        ssize_t k = pread(fd, buf + got, n - got, (off_t)(off + got));
        if (k <= 0) break;
        got += (size_t)k;
    }
    return got;
}

/* ---- block marks -----------------------------------------------------------
 * A fast open does not reread the bytes before the snapshot, so every 4 KiB
 * block of every strand has an 8-byte mark (the phi-mix chain under the
 * store's secret, lane = strand and block number) kept in snap.hdgl. A block
 * is checked against its mark the first time any of its bytes are read back
 * (fault-in, prefetch); a block that does not match makes the store refuse
 * writes, as an altered byte does at a full open, and the read fails. Marks
 * are made as bytes are written and at a full open; the last, unfinished
 * block of a strand is kept in memory and is never read back unchecked.
 * ------------------------------------------------------------------------- */
#define _BLK 4096u
typedef struct _sdig { uint64_t *dg; uint8_t *ok; size_t n, cap; uint8_t part[_BLK]; size_t plen; } _sdig_t;

static uint64_t _blk_mark(const hdgl_phimix_key_t *K, uint32_t s, uint64_t idx, const uint8_t *p, size_t n) {
    hdgl_phimix_chain_t c;
    uint64_t d[2];
    hdgl_phimix_chain_init(&c, K, ((uint64_t)s << 40) | idx);
    hdgl_phimix_chain_feed(&c, K, p, n);
    hdgl_phimix_chain_final(&c, K, (uint64_t)n, d);
    return d[0] ^ d[1];
}
static int _dig_push(_sdig_t *g, uint64_t v, uint8_t ok) {
    if (g->n == g->cap) {
        size_t nc = g->cap ? g->cap * 2 : 64;
        uint64_t *a = (uint64_t *)realloc(g->dg, sizeof(uint64_t) * nc);
        if (!a) return -1;
        g->dg = a;
        uint8_t *b = (uint8_t *)realloc(g->ok, nc);
        if (!b) return -1;
        g->ok = b; g->cap = nc;
    }
    g->dg[g->n] = v; g->ok[g->n] = ok; g->n++;
    return 0;
}
static void _dig_feed(_tier_t *t, uint32_t s, const uint8_t *p, size_t n) {
    _sdig_t *g = &t->dig[s];
    while (n) {
        if (g->plen == 0 && n >= _BLK) {               /* whole blocks straight from the caller */
            _dig_push(g, _blk_mark(&t->dk, s, g->n, p, _BLK), 1);
            p += _BLK; n -= _BLK;
            continue;
        }
        size_t k = _BLK - g->plen;
        if (k > n) k = n;
        memcpy(g->part + g->plen, p, k); g->plen += k; p += k; n -= k;
        if (g->plen == _BLK) { _dig_push(g, _blk_mark(&t->dk, s, g->n, g->part, _BLK), 1); g->plen = 0; }
    }
}
static void _dig_reset(_tier_t *t, uint32_t n) {
    for (uint32_t s = 0; s < n; s++) { t->dig[s].n = 0; t->dig[s].plen = 0; }
}
static void _dig_fail(zchg_store_t *store, uint32_t s, uint64_t blk) {
    _tier_t *t = (_tier_t *)store->_tier;
    _seal_t *se = (_seal_t *)store->_seal;
    if (se) se->bad = 1;
    if (!t->warned && !zchg_store_quiet && !getenv("HDGL_QUIET"))
        fprintf(stderr, "[HDGL-sql] %s: strand %u block %llu does not match its mark (altered bytes): writes refused\n",
                store->store_dir, s, (unsigned long long)blk);
    t->warned = 1;
}

/* bytes [off, off + n) of strand s, every whole block they touch checked
 * against its mark first. 0 ok, -1 read error or a block that does not match */
static int _read_checked(zchg_store_t *store, uint32_t s, uint64_t off, uint8_t *out, size_t n) {
    _tier_t *t = (_tier_t *)store->_tier;
    _sdig_t *g = &t->dig[s];
    uint64_t b0 = off / _BLK, b1 = (off + n + _BLK - 1) / _BLK;   /* blocks [b0, b1) */
    int need = 0;
    for (uint64_t b = b0; b < b1 && b < g->n; b++) if (!g->ok[b]) { need = 1; break; }
    if (!need) return _pread_full(store->strand_fd[s], out, n, off) == n ? 0 : -1;
    uint64_t from = b0 * _BLK, to = b1 * _BLK;
    if (to > t->slen[s]) to = t->slen[s];
    if (to < off + n) return -1;
    size_t span = (size_t)(to - from);
    uint8_t *w = (uint8_t *)malloc(span ? span : 1);
    if (!w) return -1;
    int rc = _pread_full(store->strand_fd[s], w, span, from) == span ? 0 : -1;
    for (uint64_t b = b0; rc == 0 && b < b1 && b < g->n; b++) {
        if (g->ok[b]) continue;
        if (_blk_mark(&t->dk, s, b, w + (size_t)((b - b0) * _BLK), _BLK) != g->dg[b]) { _dig_fail(store, s, b); rc = -1; break; }
        g->ok[b] = 1;
    }
    if (rc == 0) memcpy(out, w + (size_t)(off - from), n);
    free(w);
    return rc;
}

static void _tier_wrote(zchg_store_t *store, uint32_t s, const uint8_t *p, size_t n) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (!t) return;
    _ep_wbegin(store);                              /* a reader's fault-in reads the marks and lengths */
    if (t->snap_on && t->dig) _dig_feed(t, s, p, n);
    t->slen[s] += n; t->dirty = 1;
    _ep_wend(store);
}

/* a record's body is about to be replaced (_index_apply): let the old one go */
static void _tier_drop_body(zchg_store_t *store, zchg_store_record_t *r) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (r->tier == ZCHG_TIER_COLD) { if (!r->deleted) _cold_count(store, r, -1); }
    else if (t && t->hot_bytes >= r->payload_len) t->hot_bytes -= r->payload_len;
    _retire(store, r->payload);
    _retire(store, r->_cols);
    __atomic_store_n(&r->payload, NULL, __ATOMIC_RELAXED);
    r->_cols = NULL;
}

/* fetch the frame at frame_off and decode its body (no bookkeeping) */
static int _frame_body(zchg_store_t *store, zchg_store_record_t *r, const uint8_t *have,
                       char **json, size_t *jl) {
    uint8_t stack[1024], *buf = (uint8_t *)have;
    if (!buf) {
        buf = r->frame_len <= sizeof stack ? stack : (uint8_t *)malloc(r->frame_len);
        if (!buf) return -1;
        if (_read_checked(store, r->strand_id, r->frame_off, buf, r->frame_len) != 0) {
            if (buf != stack) free(buf);
            return -1;
        }
    }
    int rc = -1;
    size_t off = 0; _fr_t f;
    if (_next_frame(buf, r->frame_len, &off, &f) && off == r->frame_len &&
        _ADDR_JOIN(f.addr_lo, f.addr_hi) == r->phi_addr && f.type == ZCHG_FRAME_STORE) {
        char type[ZCHG_STORE_TYPE_MAX + 1], ref[ZCHG_STORE_REF_LEN], *key = NULL;
        int tomb = 0;
        if (_decode_payload(f.payload, f.payload_len, type, ref, &key, &tomb, json, jl) == 0) {
            free(key);
            rc = 0;
        }
    }
    if (buf != have && buf != stack) free(buf);
    return rc;
}

/* S- -> S+: one record (have = its frame bytes when the caller read them) */
static int _fault_in(zchg_store_t *store, zchg_store_record_t *r, const uint8_t *have) {
    _tier_t *t = (_tier_t *)store->_tier;
    char *json = NULL; size_t jl = 0;
    if (_frame_body(store, r, have, &json, &jl) != 0) return -1;
    __atomic_store_n(&r->payload_len, jl, __ATOMIC_RELAXED);
    __atomic_store_n(&r->payload, json, __ATOMIC_RELAXED);
    r->echo_w = 0.3f + 0.7f * r->echo_w;                   /* promotion: the store's EMA */
    __atomic_store_n(&r->tier, (uint8_t)ZCHG_TIER_HOT, __ATOMIC_RELAXED);
    if (!r->deleted) _cold_count(store, r, -1);
    t->hot_bytes += jl;
    t->faults++;
    return 0;
}

int zchg_store_touch_slow(zchg_store_t *store, zchg_store_record_t *r) {
    if (!store || !r) return -1;
    if (__atomic_load_n(&r->tier, __ATOMIC_RELAXED) == ZCHG_TIER_HOT) return 0;
    _ep_wbegin(store);
    int rc = __atomic_load_n(&r->tier, __ATOMIC_RELAXED) == ZCHG_TIER_HOT ? 0 : _fault_in(store, r, NULL);
    _ep_wend(store);
    return rc;
}

/* S+ -> S-: drop the body (the frame is on disk) */
static void _evict(zchg_store_t *store, zchg_store_record_t *r) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (r->tier != ZCHG_TIER_HOT || r->deleted || r->frame_len == 0) return;
    if (r->frame_off + r->frame_len > t->slen[r->strand_id]) return;   /* still in the write buffer */
    t->hot_bytes -= r->payload_len <= t->hot_bytes ? r->payload_len : t->hot_bytes;
    _retire(store, r->payload);
    _retire(store, r->_cols);
    __atomic_store_n(&r->payload, NULL, __ATOMIC_RELAXED);
    r->_cols = NULL;
    __atomic_store_n(&r->tier, (uint8_t)ZCHG_TIER_COLD, __ATOMIC_RELAXED);
    _cold_count(store, r, +1);
    t->evictions++;
}

static size_t _rec_total(zchg_store_t *store) {
    size_t n = 0;
    for (_rec_slab_t *sl = (_rec_slab_t *)store->_slabs; sl; sl = sl->next) n += sl->used;
    return n;
}

/* ECHO: contract S+ until it is back under 7/8 of the budget */
static void _echo(zchg_store_t *store) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (!t || !t->budget) return;
    _ep_wbegin(store);
    size_t target = t->budget - t->budget / 8, total = _rec_total(store);
    if (t->hot_bytes <= t->budget || !total) { _ep_wend(store); return; }
    for (size_t step = 0; step < total * 24 && t->hot_bytes > target; step++) {
        if (!t->hand || t->hand_pos >= t->hand->used) {
            t->hand = t->hand ? t->hand->next : NULL;
            if (!t->hand) t->hand = (_rec_slab_t *)store->_slabs;
            t->hand_pos = 0;
            continue;
        }
        zchg_store_record_t *r = &t->hand->r[t->hand_pos++];
        t->steps++;
        if (r->tier != ZCHG_TIER_HOT || r->deleted) continue;
        r->echo_w *= (float)_INV_PHI;
        if (r->echo_w < t->floor) _evict(store, r);
    }
    _ep_wend(store);
}

/* the end of a statement: ECHO if S+ is over budget; free what readers let go */
static void _stmt_end(zchg_store_t *store) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (t && t->hold == 0 && t->budget) _echo(store);
    _ep_turn(store);
}

void zchg_store_tier_enter(zchg_store_t *store) {
    if (store && store->_tier) ((_tier_t *)store->_tier)->hold++;
}
void zchg_store_tier_leave(zchg_store_t *store) {
    _tier_t *t = store ? (_tier_t *)store->_tier : NULL;
    if (!t) return;
    if (t->hold > 0) t->hold--;
    if (t->hold == 0) _stmt_end(store);
}
void zchg_store_echo(zchg_store_t *store) {
    _tier_t *t = store ? (_tier_t *)store->_tier : NULL;
    if (t && t->hold == 0) _echo(store);
}

void zchg_store_set_hot_budget(zchg_store_t *store, size_t bytes) {
    _tier_t *t = store ? (_tier_t *)store->_tier : NULL;
    if (!t) return;
    t->budget = bytes;
    if (t->hold == 0) _echo(store);
}

void zchg_store_tier_stats(zchg_store_t *store, zchg_tier_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    _tier_t *t = store ? (_tier_t *)store->_tier : NULL;
    if (!t) return;
    _ep_wbegin(store);
    out->hot_bytes = t->hot_bytes; out->hot_budget = t->budget;
    out->faults = t->faults; out->evictions = t->evictions; out->echo_steps = t->steps;
    out->cold_records = t->cold; out->fast_open = t->fast; out->snap_stmt = t->snap_stmt;
    _epoch_t *e = (_epoch_t *)store->_epoch;
    out->epoch_flips = e ? e->flips : 0;
    _ep_wend(store);
}

zchg_store_record_t *zchg_store_find_addr(zchg_store_t *store, uint64_t phi_addr) {
    return store ? _index_find(store->index, store->index_cap, phi_addr) : NULL;
}

/* every cold row of one type back into S+, reading the strands in order */
typedef struct { uint32_t s; uint64_t off; zchg_store_record_t *r; } _pf_t;
static int _pf_cmp(const void *a, const void *b) {
    const _pf_t *x = (const _pf_t *)a, *y = (const _pf_t *)b;
    if (x->s != y->s) return x->s < y->s ? -1 : 1;
    return x->off < y->off ? -1 : x->off > y->off;
}
static void _prefetch(zchg_store_t *store, _type_list_t *tl) {
    size_t m = 0;
    _ep_wbegin(store);
    _pf_t *v = tl->ncold ? (_pf_t *)malloc(sizeof(_pf_t) * tl->ncold) : NULL;
    if (!v) { _ep_wend(store); return; }
    for (size_t i = 0; i < tl->n && m < tl->ncold; i++) {
        zchg_store_record_t *r = tl->recs[i];
        if (r->tier == ZCHG_TIER_COLD && !r->deleted) { v[m].s = r->strand_id; v[m].off = r->frame_off; v[m].r = r; m++; }
    }
    qsort(v, m, sizeof *v, _pf_cmp);
    const size_t WIN = (size_t)1 << 20;
    _tier_t *t = (_tier_t *)store->_tier;
    uint8_t *buf = (uint8_t *)malloc(WIN + 2 * _BLK);
    if (!buf) { free(v); _ep_wend(store); return; }
    size_t i = 0;
    while (i < m) {
        uint32_t s = v[i].s;
        uint64_t from = v[i].off;
        size_t j = i, span = 0;
        while (j < m && v[j].s == s && v[j].off + v[j].r->frame_len - from <= WIN) { span = (size_t)(v[j].off + v[j].r->frame_len - from); j++; }
        if (j == i) { _fault_in(store, v[i].r, NULL); i++; continue; }   /* one frame larger than the window */
        if (span > WIN) span = WIN;
        /* whole blocks around the frames, each checked against its mark once */
        _sdig_t *g = &t->dig[s];
        uint64_t a0 = from - from % _BLK, a1 = from + span;
        a1 = a1 + (_BLK - a1 % _BLK) % _BLK;
        if (a1 > t->slen[s]) a1 = t->slen[s];
        size_t got = _pread_full(store->strand_fd[s], buf, (size_t)(a1 - a0), a0);
        int okw = got == (size_t)(a1 - a0);
        for (uint64_t bk = a0 / _BLK; okw && bk * _BLK < a1 && bk < g->n; bk++) {
            if (g->ok[bk]) continue;
            if (_blk_mark(&t->dk, s, bk, buf + (size_t)(bk * _BLK - a0), _BLK) != g->dg[bk]) { _dig_fail(store, s, bk); okw = 0; break; }
            g->ok[bk] = 1;
        }
        for (; i < j; i++) {
            zchg_store_record_t *r = v[i].r;
            size_t at = (size_t)(r->frame_off - a0);
            if (r->tier == ZCHG_TIER_COLD && okw) _fault_in(store, r, buf + at);
        }
    }
    _ep_wend(store);
    free(buf); free(v);
}

/* ---- snapshot blobs (named data a layer above keeps in snap.hdgl) -------- */
const void *zchg_store_snap_blob(zchg_store_t *store, const char *name, size_t *len) {
    _tier_t *t = store ? (_tier_t *)store->_tier : NULL;
    if (len) *len = 0;
    if (!t || !name) return NULL;
    for (size_t i = 0; i < t->nin; i++)
        if (!strcmp(t->in[i].name, name)) { if (len) *len = t->in[i].len; return t->in[i].data; }
    return NULL;
}

int zchg_store_snap_put(zchg_store_t *store, const char *name, const void *data, size_t len) {
    _tier_t *t = store ? (_tier_t *)store->_tier : NULL;
    if (!t || !name || strlen(name) >= 64) return -1;
    size_t have = 0;
    const void *old = zchg_store_snap_blob(store, name, &have);
    for (size_t i = 0; i < t->nout; i++)
        if (!strcmp(t->out[i].name, name)) { free(t->out[i].data); t->out[i] = t->out[--t->nout]; break; }
    if (!data) {                                    /* drop: not carried into the next checkpoint */
        for (size_t i = 0; i < t->nin; i++)
            if (!strcmp(t->in[i].name, name)) { free(t->in[i].data); t->in[i] = t->in[--t->nin]; t->dirty = 1; break; }
        return 0;
    }
    _blob_t *n = (_blob_t *)realloc(t->out, sizeof(_blob_t) * (t->nout + 1));
    if (!n) return -1;
    t->out = n;
    _blob_t *b = &t->out[t->nout];
    memset(b, 0, sizeof *b);
    strcpy(b->name, name);
    b->data = (uint8_t *)malloc(len ? len : 1);
    if (!b->data) return -1;
    if (len) memcpy(b->data, data, len);
    b->len = len;
    t->nout++;
    if (!old || have != len || memcmp(old, data, len)) t->dirty = 1;
    return 0;
}

static void _blobs_free(_blob_t *b, size_t n) { for (size_t i = 0; i < n; i++) free(b[i].data); free(b); }

/* ============================================================================
 * v0.6  TRACE_COMMIT checkpoint: snap.hdgl
 * ============================================================================
 * Written at close (and by zchg_store_checkpoint): the whole index (every
 * record's key, type, address, frame offset, authority, time, deleted flag,
 * its slot), the type lists with their versions, the strand signals, and the
 * named blobs of the layer above (the SQL column snapshots).
 *
 *   0  "HDGLSNAP"   8  u32 version (1)   12 u32 strands
 *   16 u64 statement number   24 sign[20] of that statement
 *   44 u64 where its record starts in signs.hdgl   52 u64 signs.hdgl length
 *   60 u64 body length   68 whole[8]   76 u64 strand length x strands, body
 *
 * "whole" is the phi-mix of every other byte, under the store's secret,
 * sealed with the statement number and its sign: the snapshot belongs to
 * one statement of one store. On open, a snapshot is used only if it is
 * whole, signs.hdgl still holds that statement with that sign at that
 * place, and every strand is at least as long as it was. Then only the
 * statements after it are checked and only their frames are read; records
 * start in S- and come to S+ when read. Anything else: the full open.
 * Older versions never open snap.hdgl, and v0.6 reads stores without one.
 * ------------------------------------------------------------------------- */
#define _SN_MAGIC "HDGLSNAP"
#define _SN_VER   1
#define _SN_HDR   76

typedef struct { uint8_t *p; size_t n, cap; int oom; } _sb_t;
static void _sb_need(_sb_t *b, size_t k) {
    if (b->oom || b->n + k <= b->cap) return;
    size_t nc = b->cap ? b->cap : 4096;
    while (nc < b->n + k) nc *= 2;
    uint8_t *q = (uint8_t *)realloc(b->p, nc);
    if (!q) { b->oom = 1; return; }
    b->p = q; b->cap = nc;
}
static void _sb_bytes(_sb_t *b, const void *s, size_t k) { _sb_need(b, k); if (!b->oom) { memcpy(b->p + b->n, s, k); b->n += k; } }
static void _sb_u8(_sb_t *b, uint8_t v) { _sb_bytes(b, &v, 1); }
static void _sb_u16(_sb_t *b, uint16_t v) { uint8_t x[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; _sb_bytes(b, x, 2); }
static void _sb_u32(_sb_t *b, uint32_t v) { uint8_t x[4]; _put32(x, v); _sb_bytes(b, x, 4); }
static void _sb_u64(_sb_t *b, uint64_t v) { uint8_t x[8]; _put64(x, v); _sb_bytes(b, x, 8); }
static void _sb_f64(_sb_t *b, double d) { uint64_t v; memcpy(&v, &d, 8); _sb_u64(b, v); }

typedef struct { const uint8_t *p, *e; int bad; } _rd_t;
static const uint8_t *_rd_take(_rd_t *r, size_t k) { if (r->bad || (size_t)(r->e - r->p) < k) { r->bad = 1; return NULL; } const uint8_t *q = r->p; r->p += k; return q; }
static uint8_t  _rd_u8(_rd_t *r)  { const uint8_t *q = _rd_take(r, 1); return q ? q[0] : 0; }
static uint16_t _rd_u16(_rd_t *r) { const uint8_t *q = _rd_take(r, 2); return q ? (uint16_t)(q[0] | q[1] << 8) : 0; }
static uint32_t _rd_u32(_rd_t *r) { const uint8_t *q = _rd_take(r, 4); return q ? _get32(q) : 0; }
static uint64_t _rd_u64(_rd_t *r) { const uint8_t *q = _rd_take(r, 8); return q ? _get64(q) : 0; }
static double   _rd_f64(_rd_t *r) { uint64_t v = _rd_u64(r); double d; memcpy(&d, &v, 8); return d; }

/* the snapshot's own mark: every byte but the mark, keyed, bound to one statement */
static void _snap_whole(const hdgl_phimix_key_t *K, uint64_t stmt, const uint8_t prev[_SG_SIGN],
                        const uint8_t *a, size_t an, const uint8_t *b, size_t bn, uint8_t out[8]) {
    hdgl_phimix_chain_t c;
    hdgl_phimix_seal_t S;
    uint64_t d[2];
    uint8_t o[_SG_SIGN];
    hdgl_phimix_chain_init(&c, K, 0x534E4150u);            /* "SNAP": a lane of its own */
    hdgl_phimix_chain_feed(&c, K, a, an);
    hdgl_phimix_chain_feed(&c, K, b, bn);
    hdgl_phimix_chain_final(&c, K, (uint64_t)(an + bn), d);
    hdgl_phimix_seal_begin(&S, K, stmt);
    S.s0 ^= _get64(prev); S.s1 ^= _get64(prev + 8); S.s3 ^= (uint64_t)_get32(prev + 16);
    hdgl_phimix_seal_rounds(&S, K, 4);
    hdgl_phimix_seal_strand(&S, K, d, (uint64_t)(an + bn));
    hdgl_phimix_seal_end(&S, K, o);
    memcpy(out, o, 8);
}

static const hdgl_phimix_key_t *_snap_key(zchg_store_t *store, hdgl_phimix_key_t *tmp) {
    _seal_t *se = (_seal_t *)store->_seal;
    if (se && se->on) return &se->key;
    hdgl_phimix_key(tmp, "", 0);
    return tmp;
}

static int _write_file_atomic(const char *dir, const char *name, const uint8_t *a, size_t an,
                              const uint8_t *b, size_t bn) {
    char tmp[700], fin[700];
    snprintf(tmp, sizeof tmp, "%s/%s.tmp", dir, name);
    snprintf(fin, sizeof fin, "%s/%s", dir, name);
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | HDGL_O_BINARY, 0644);
    if (fd < 0) return -1;
    int ok = pwrite(fd, a, an, 0) == (ssize_t)an && (bn == 0 || pwrite(fd, b, bn, (off_t)an) == (ssize_t)bn);
    if (ok && fsync(fd) != 0) ok = 0;
    close(fd);
    if (!ok || hdgl_replace_file(tmp, fin) != 0) { remove(tmp); return -1; }
    return 0;
}

int zchg_store_checkpoint(zchg_store_t *store) {
    if (!store || !store->_tier) return -1;
    _tier_t *t = (_tier_t *)store->_tier;
    _seal_t *se = (_seal_t *)store->_seal;
    if (_flush_all(store) != 0) return -1;
    if (se && (se->bad || se->stmt == 0)) return 0;        /* nothing signed to bind to */
    uint32_t n = store->strand_count;
    _sb_t b = { 0 };
    _sb_u32(&b, store->index_cap);
    _sb_u32(&b, store->index_used);
    _sb_u32(&b, store->_ntypes);
    _type_list_t *tl = (_type_list_t *)store->_types;
    /* types: name, version, row count */
    for (uint32_t ti = 0; ti < store->_ntypes; ti++) {
        _type_list_t *ty = &tl[ti];
        size_t l = strnlen(ty->type, ZCHG_STORE_TYPE_MAX);
        _sb_u8(&b, (uint8_t)l); _sb_bytes(&b, ty->type, l);
        _sb_u64(&b, ty->ver);
        _sb_u64(&b, (uint64_t)ty->n);
    }
    /* records in slot order (one pass over the index) */
    uint32_t last_t = 0;
    for (uint32_t sl = 0; sl < store->index_cap; sl++) {
        zchg_store_record_t *r = store->index[sl];
        if (!r) continue;
        if (last_t >= store->_ntypes || strncmp(tl[last_t].type, r->record_type, ZCHG_STORE_TYPE_MAX))
            for (last_t = 0; last_t < store->_ntypes && strncmp(tl[last_t].type, r->record_type, ZCHG_STORE_TYPE_MAX); last_t++) ;
        if (last_t >= store->_ntypes) { b.oom = 1; break; }
        _sb_u32(&b, sl); _sb_u16(&b, (uint16_t)last_t);
        _sb_u64(&b, r->phi_addr); _sb_u32(&b, r->strand_id);
        _sb_u64(&b, r->frame_off); _sb_u32(&b, r->frame_len);
        _sb_f64(&b, r->authority_w); _sb_u64(&b, r->last_ts); _sb_u8(&b, r->deleted);
        size_t rl = strnlen(r->lattice_ref, 16);
        _sb_u8(&b, (uint8_t)rl); _sb_bytes(&b, r->lattice_ref, rl);
        if (r->key) { size_t kl = strlen(r->key); _sb_u16(&b, (uint16_t)kl); _sb_bytes(&b, r->key, kl); }
        else _sb_u16(&b, 0xFFFF);
    }
    /* each type's rows in list order, as slots (records are found from their slot, no search) */
    if (store->_ntypes > 0xFFFF) b.oom = 1;
    for (uint32_t ti = 0; ti < store->_ntypes; ti++) {
        _type_list_t *ty = &tl[ti];
        for (size_t i = 0; i < ty->n; i++) {
            zchg_store_record_t *r = ty->recs[i];
            uint32_t s = _slot(r->phi_addr, store->index_cap);
            while (store->index[s] != r) s = (s + 1) & (store->index_cap - 1);
            _sb_u32(&b, s);
        }
    }
    for (uint32_t s = 0; s < n; s++) {
        _sb_f64(&b, store->strands[s].authority_w);
        _sb_u64(&b, store->strands[s].record_count);
        _sb_u64(&b, store->strands[s].frame_count);
    }
    for (uint32_t s = 0; s < n; s++) {             /* block marks */
        _sdig_t *g = &t->dig[s];
        _sb_u64(&b, (uint64_t)g->n);
        for (size_t i = 0; i < g->n; i++) _sb_u64(&b, g->dg[i]);
        _sb_u32(&b, (uint32_t)g->plen);
        _sb_u64(&b, _blk_mark(&t->dk, s, g->n, g->part, g->plen));
    }
    /* blobs: the new ones, and the ones this open loaded that nothing replaced */
    uint32_t nkeep = 0;
    for (size_t i = 0; i < t->nin; i++) {
        int over = 0;
        for (size_t j = 0; j < t->nout && !over; j++) over = !strcmp(t->out[j].name, t->in[i].name);
        nkeep += !over;
    }
    _sb_u32(&b, (uint32_t)t->nout + nkeep);
    for (size_t i = 0; i < t->nout; i++) {
        size_t nl = strlen(t->out[i].name);
        _sb_u8(&b, (uint8_t)nl); _sb_bytes(&b, t->out[i].name, nl);
        _sb_u64(&b, t->out[i].len); _sb_bytes(&b, t->out[i].data, t->out[i].len);
    }
    for (size_t i = 0; i < t->nin; i++) {
        int over = 0;
        for (size_t j = 0; j < t->nout && !over; j++) over = !strcmp(t->out[j].name, t->in[i].name);
        if (over) continue;
        size_t nl = strlen(t->in[i].name);
        _sb_u8(&b, (uint8_t)nl); _sb_bytes(&b, t->in[i].name, nl);
        _sb_u64(&b, t->in[i].len); _sb_bytes(&b, t->in[i].data, t->in[i].len);
    }
    if (b.oom) { free(b.p); return -1; }
    size_t hn = _SN_HDR + 8 * (size_t)n;
    uint8_t *h = (uint8_t *)calloc(1, hn);
    if (!h) { free(b.p); return -1; }
    memcpy(h, _SN_MAGIC, 8); _put32(h + 8, _SN_VER); _put32(h + 12, n);
    _put64(h + 16, se ? se->stmt : 0);
    if (se) memcpy(h + 24, se->prev, _SG_SIGN);
    _put64(h + 44, se ? se->last_off : 0);
    _put64(h + 52, se ? se->flen : 0);
    _put64(h + 60, (uint64_t)b.n);
    for (uint32_t s = 0; s < n; s++) _put64(h + _SN_HDR + 8 * (size_t)s, t->slen[s]);
    hdgl_phimix_key_t tmpk;
    const hdgl_phimix_key_t *K = _snap_key(store, &tmpk);
    /* the mark covers the header (but the mark), the strand lengths and the body */
    uint8_t *cover = (uint8_t *)malloc(hn - 8);
    if (!cover) { free(h); free(b.p); return -1; }
    memcpy(cover, h, 68); memcpy(cover + 68, h + _SN_HDR, hn - _SN_HDR);
    _snap_whole(K, se ? se->stmt : 0, h + 24, cover, hn - 8, b.p ? b.p : (const uint8_t *)"", b.n, h + 68);
    free(cover);
    int rc = _write_file_atomic(store->store_dir, "snap.hdgl", h, hn, b.p, b.n);
    free(h); free(b.p);
    if (rc == 0) { t->dirty = 0; t->snap_stmt = se ? se->stmt : 0; }
    return rc;
}

/* undo a half-loaded snapshot: back to an empty index */
static void _mem_reset(zchg_store_t *store) {
    for (_rec_slab_t *sl = (_rec_slab_t *)store->_slabs; sl; sl = sl->next)
        for (size_t i = 0; i < sl->used; i++) { free(sl->r[i].payload); free(sl->r[i].key); free(sl->r[i]._cols); }
    _rec_slabs_free(store);
    if (store->_types) {
        _type_list_t *tl = (_type_list_t *)store->_types;
        for (uint32_t i = 0; i < store->_ntypes; i++) { free(tl[i].recs); free(tl[i].log); }
        free(store->_types);
    }
    store->_types = NULL; store->_ntypes = store->_types_cap = 0;
    memset(store->index, 0, sizeof(*store->index) * store->index_cap);
    store->index_used = 0;
    for (uint32_t s = 0; s < store->strand_count; s++) {
        store->strands[s].authority_w = 0; store->strands[s].record_count = 0; store->strands[s].frame_count = 0;
    }
    _tier_t *t = (_tier_t *)store->_tier;
    t->hot_bytes = 0; t->cold = 0; t->hand = NULL; t->hand_pos = 0;
    _blobs_free(t->in, t->nin); t->in = NULL; t->nin = 0;
}

static uint8_t *_pread_range(int fd, uint64_t from, uint64_t to, size_t *got_out) {
    size_t want = (size_t)(to - from), got = 0;
    uint8_t *b = (uint8_t *)malloc(want ? want : 1);
    if (!b) return NULL;
    while (got < want) {
        ssize_t k = pread(fd, b + got, want - got, (off_t)(from + got));
        if (k <= 0) break;
        got += (size_t)k;
    }
    *got_out = got;
    return b;
}

static int _signs_walk(zchg_store_t *store, const uint8_t *f, size_t fl, size_t off, uint64_t fbase,
                       uint8_t **buf, const uint64_t *base, size_t *len, size_t *end);
static void _load_strand(zchg_store_t *store, uint32_t strand_id, const uint8_t *buf, size_t len, uint64_t base);

/* 1: opened from snap.hdgl; 0: not used (the full open runs) */
static int _snap_try(zchg_store_t *store) {
    _tier_t *t = (_tier_t *)store->_tier;
    _seal_t *se = (_seal_t *)store->_seal;
    uint32_t n = store->strand_count;
    char path[700];
    snprintf(path, sizeof path, "%s/snap.hdgl", store->store_dir);
    int fd = open(path, O_RDONLY | HDGL_O_BINARY);
    if (fd < 0) return 0;
    size_t sl = 0;
    uint8_t *sn = _read_all(fd, &sl);
    close(fd);
    if (!sn) return 0;
    int used = 0;
    uint8_t **buf = (uint8_t **)calloc(n, sizeof *buf);
    size_t *len = (size_t *)calloc(n, sizeof *len);
    uint64_t *size = (uint64_t *)calloc(n, sizeof *size);
    uint8_t *sg = NULL;
    if (!buf || !len || !size) goto out;
    size_t hn = _SN_HDR + 8 * (size_t)n;
    if (sl < hn || memcmp(sn, _SN_MAGIC, 8) || _get32(sn + 8) != _SN_VER || _get32(sn + 12) != n) goto out;
    uint64_t stmt = _get64(sn + 16), rec_off = _get64(sn + 44), sg_len = _get64(sn + 52), body_len = _get64(sn + 60);
    if (body_len != sl - hn) goto out;
    {   /* the mark */
        hdgl_phimix_key_t tmpk;
        const hdgl_phimix_key_t *K = _snap_key(store, &tmpk);
        uint8_t *cover = (uint8_t *)malloc(hn - 8), w[8], dd = 0;
        if (!cover) goto out;
        memcpy(cover, sn, 68); memcpy(cover + 68, sn + _SN_HDR, hn - _SN_HDR);
        _snap_whole(K, stmt, sn + 24, cover, hn - 8, sn + hn, (size_t)body_len, w);
        free(cover);
        for (int i = 0; i < 8; i++) dd |= w[i] ^ sn[68 + i];
        if (dd) goto out;
    }
    for (uint32_t s = 0; s < n; s++) {
        struct stat st;
        uint64_t want = _get64(sn + _SN_HDR + 8 * (size_t)s);
        if (fstat(store->strand_fd[s], &st) != 0 || (uint64_t)st.st_size < want) goto out;
        size[s] = (uint64_t)st.st_size;
        t->slen[s] = want;
    }
    size_t sg_size = 0;
    if (se && se->on) {
        /* the statement it was taken at: still there, at its place, with its sign */
        struct stat st;
        if (stmt == 0 || fstat(se->fd, &st) != 0 || (uint64_t)st.st_size < sg_len || rec_off < _SG_HDR || rec_off + 12 > sg_len) goto out;
        uint8_t hd[_SG_HDR];
        if (pread(se->fd, hd, _SG_HDR, 0) != _SG_HDR || memcmp(hd, _SG_MAGIC, 8) || _get32(hd + 8) != _SG_VER || _get32(hd + 12) != n) goto out;
        size_t rl = 0;
        uint8_t *rec = _pread_range(se->fd, rec_off, sg_len, &rl);
        if (!rec) goto out;
        int ok = rl == sg_len - rec_off && rl >= 12;
        uint32_t k = ok ? _get32(rec + 8) : 0;
        ok = ok && k >= 1 && k <= n && _sg_rec_size(k) == rl && _get64(rec) == stmt;
        if (ok) {
            uint8_t w[8], dd = 0;
            _sg_whole(&se->open, rec, rl, w);
            for (int i = 0; i < 8; i++) dd |= w[i] ^ rec[rl - 8 + i];
            for (int i = 0; i < _SG_SIGN; i++) dd |= sn[24 + i] ^ rec[rl - 8 - _SG_SIGN + i];
            for (uint32_t i = 0; i < k && !dd; i++) {
                const uint8_t *e = rec + 12 + 20 * (size_t)i;
                uint32_t s = _get32(e);
                if (s >= n || _get64(e + 4) + _get64(e + 12) != t->slen[s]) dd = 1;
            }
            ok = !dd;
        }
        free(rec);
        if (!ok) goto out;
        sg = _pread_range(se->fd, sg_len, (uint64_t)st.st_size, &sg_size);
        if (!sg) goto out;
    } else if (stmt != 0) goto out;

    /* the body: index, types, strand signals, blobs */
    {
        _rd_t rd = { sn + hn, sn + sl, 0 };
        uint32_t cap = _rd_u32(&rd), used_slots = _rd_u32(&rd), nt = _rd_u32(&rd);
        if (rd.bad || cap == 0 || (cap & (cap - 1)) || cap > ZCHG_STORE_INDEX_CAP_MAX || used_slots > cap) goto out;
        if (cap != store->index_cap) {
            zchg_store_record_t **ni = (zchg_store_record_t **)calloc(cap, sizeof *ni);
            if (!ni) goto out;
            free(store->index); store->index = ni; store->index_cap = cap;
        }
        uint64_t seen = 0, listed = 0;
        if (nt > 0xFFFF) goto out;
        _type_list_t **tys = (_type_list_t **)calloc(nt ? nt : 1, sizeof *tys);
        if (!tys) goto out;
        for (uint32_t ti = 0; ti < nt && !rd.bad; ti++) {
            uint8_t tlen = _rd_u8(&rd);
            const uint8_t *tn = _rd_take(&rd, tlen);
            uint64_t ver = _rd_u64(&rd), cnt = _rd_u64(&rd);
            if (rd.bad || tlen > ZCHG_STORE_TYPE_MAX || cnt > used_slots) { rd.bad = 1; break; }
            char tname[ZCHG_STORE_TYPE_MAX + 1] = { 0 };
            memcpy(tname, tn, tlen);
            _type_list_t *ty = _type_list(store, tname, 1);
            if (!ty || ty->n || ty->recs) { rd.bad = 1; break; }    /* a name twice */
            tys[ti] = ty;
            ty->ver = ver; ty->log_from = ver; ty->nlog = 0;
            ty->recs = (zchg_store_record_t **)malloc(sizeof(*ty->recs) * (size_t)(cnt ? cnt : 1));
            if (!ty->recs) { rd.bad = 1; break; }
            ty->cap = (size_t)(cnt ? cnt : 1);
            ty->n = (size_t)cnt;                                     /* filled from the slots below */
            listed += cnt;
        }
        /* _type_list may have moved the array while it grew: take the pointers again */
        for (uint32_t ti = 0; ti < nt && !rd.bad; ti++) tys[ti] = &((_type_list_t *)store->_types)[ti];
        for (uint64_t i = 0; i < used_slots && !rd.bad; i++) {
            uint32_t slot = _rd_u32(&rd);
            uint16_t ti = _rd_u16(&rd);
            uint64_t phi = _rd_u64(&rd);
            uint32_t strand = _rd_u32(&rd);
            uint64_t foff = _rd_u64(&rd);
            uint32_t flen = _rd_u32(&rd);
            double aw = _rd_f64(&rd);
            uint64_t ts = _rd_u64(&rd);
            uint8_t del = _rd_u8(&rd), rl = _rd_u8(&rd);
            const uint8_t *ref = _rd_take(&rd, rl);
            uint16_t kl = _rd_u16(&rd);
            const uint8_t *key = kl == 0xFFFF ? NULL : _rd_take(&rd, kl);
            if (rd.bad || slot >= cap || ti >= nt || strand >= n || rl > 16 || store->index[slot] ||
                foff + flen > t->slen[strand] || _strand_of(phi, n) != strand) { rd.bad = 1; break; }
            zchg_store_record_t *r = _rec_alloc(store);
            if (!r) { rd.bad = 1; break; }
            r->phi_addr = phi; r->strand_id = strand;
            memcpy(r->record_type, tys[ti]->type, sizeof r->record_type);
            memcpy(r->lattice_ref, ref, rl);
            r->authority_w = aw; r->last_ts = ts; r->deleted = del ? 1 : 0;
            r->frame_off = foff; r->frame_len = flen;
            r->tier = ZCHG_TIER_COLD; r->echo_w = (float)aw;
            r->payload = NULL; r->payload_len = 0;
            if (key) {
                r->key = (char *)malloc((size_t)kl + 1);
                if (!r->key) { rd.bad = 1; break; }
                memcpy(r->key, key, kl); r->key[kl] = 0;
            }
            store->index[slot] = r;
            if (!r->deleted) { tys[ti]->ncold++; t->cold++; }
            seen++;
        }
        for (uint32_t ti = 0; ti < nt && !rd.bad; ti++) {
            _type_list_t *ty = tys[ti];
            for (size_t i = 0; i < ty->n && !rd.bad; i++) {
                uint32_t slot = _rd_u32(&rd);
                zchg_store_record_t *r = rd.bad || slot >= cap ? NULL : store->index[slot];
                if (!r || strncmp(r->record_type, ty->type, ZCHG_STORE_TYPE_MAX)) { rd.bad = 1; break; }
                ty->recs[i] = r;
            }
        }
        free(tys);
        if (listed != used_slots) rd.bad = 1;
        if (rd.bad || seen != used_slots) goto out;
        store->index_used = used_slots;
        for (uint32_t s = 0; s < n; s++) {
            store->strands[s].authority_w = _rd_f64(&rd);
            store->strands[s].record_count = _rd_u64(&rd);
            store->strands[s].frame_count = _rd_u64(&rd);
        }
        _dig_reset(t, n);
        for (uint32_t s = 0; s < n && !rd.bad; s++) {   /* block marks; the unfinished block is read and checked now */
            _sdig_t *g = &t->dig[s];
            uint64_t nb = _rd_u64(&rd);
            if (rd.bad || nb > t->slen[s] / _BLK + 1) { rd.bad = 1; break; }
            for (uint64_t i = 0; i < nb && !rd.bad; i++) if (_dig_push(g, _rd_u64(&rd), 0) != 0) rd.bad = 1;
            uint32_t pl = _rd_u32(&rd);
            uint64_t pm = _rd_u64(&rd);
            if (rd.bad || pl >= _BLK || nb * _BLK + pl != t->slen[s]) { rd.bad = 1; break; }
            if (pl && _pread_full(store->strand_fd[s], g->part, pl, nb * _BLK) != pl) { rd.bad = 1; break; }
            g->plen = pl;
            if (_blk_mark(&t->dk, s, nb, g->part, pl) != pm) { rd.bad = 1; break; }
        }
        uint32_t nb = _rd_u32(&rd);
        for (uint32_t i = 0; i < nb && !rd.bad; i++) {
            uint8_t nl = _rd_u8(&rd);
            const uint8_t *nm = _rd_take(&rd, nl);
            uint64_t bl = _rd_u64(&rd);
            const uint8_t *bd = _rd_take(&rd, (size_t)bl);
            if (rd.bad || nl >= 64) { rd.bad = 1; break; }
            _blob_t *nbp = (_blob_t *)realloc(t->in, sizeof(_blob_t) * (t->nin + 1));
            if (!nbp) { rd.bad = 1; break; }
            t->in = nbp;
            _blob_t *b = &t->in[t->nin];
            memset(b, 0, sizeof *b);
            memcpy(b->name, nm, nl);
            b->data = (uint8_t *)malloc(bl ? (size_t)bl : 1);
            if (!b->data) { rd.bad = 1; break; }
            memcpy(b->data, bd, (size_t)bl); b->len = (size_t)bl;
            t->nin++;
        }
        if (rd.bad || rd.p != rd.e) goto out;
    }

    /* the tail: bytes written after the snapshot */
    for (uint32_t s = 0; s < n; s++) {
        buf[s] = _pread_range(store->strand_fd[s], t->slen[s], size[s], &len[s]);
        if (!buf[s] || len[s] != size[s] - t->slen[s]) goto out;
    }
    if (se && se->on) {
        se->stmt = stmt; memcpy(se->prev, sn + 24, _SG_SIGN); se->last_off = rec_off;
        for (uint32_t s = 0; s < n; s++) se->vlen[s] = t->slen[s];
        size_t end = 0;
        if (!_signs_walk(store, sg, sg_size, 0, sg_len, buf, t->slen, len, &end)) goto out;
        se->flen = sg_len + end;
        if ((uint64_t)sg_size + sg_len > se->flen && ftruncate(se->fd, (off_t)se->flen) != 0) goto out;
        for (uint32_t s = 0; s < n; s++) {
            size_t keep = (size_t)(se->vlen[s] - t->slen[s]);
            if (size[s] > se->vlen[s] && ftruncate(store->strand_fd[s], (off_t)se->vlen[s]) != 0) goto out;
            len[s] = keep;
        }
        se->dirty = 0;
    }
    int tail = 0;
    for (uint32_t s = 0; s < n; s++) {
        if (len[s]) { _load_strand(store, s, buf[s], len[s], t->slen[s]); _dig_feed(t, s, buf[s], len[s]); tail = 1; }
        t->slen[s] += len[s];
    }
    t->fast = 1;
    t->snap_stmt = stmt;
    t->dirty = tail;
    used = 1;
out:
    if (!used) {
        _mem_reset(store);
        if (se) { se->stmt = 0; memset(se->prev, 0, _SG_SIGN); se->flen = 0; se->last_off = 0; for (uint32_t s = 0; s < n; s++) se->vlen[s] = 0; }
        for (uint32_t s = 0; s < n; s++) t->slen[s] = 0;
        _dig_reset(t, n);
    }
    if (buf) for (uint32_t s = 0; s < n; s++) free(buf[s]);
    free(buf); free(len); free(size); free(sg); free(sn);
    return used;
}

static int _tier_init(zchg_store_t *store) {
    _tier_t *t = (_tier_t *)calloc(1, sizeof *t);
    if (!t) return -1;
    t->slen = (uint64_t *)calloc(store->strand_count, sizeof(uint64_t));
    if (!t->slen) { free(t); return -1; }
    t->floor = _ECHO_FLOOR;
    t->dig = (_sdig_t *)calloc(store->strand_count, sizeof(_sdig_t));
    if (!t->dig) { free(t->slen); free(t); return -1; }
    _seal_t *se = (_seal_t *)store->_seal;
    if (se && se->on) t->dk = se->key; else hdgl_phimix_key(&t->dk, "", 0);
    const char *b = getenv("HDGL_HOT_BUDGET");
    if (b && *b) {
        char *e = NULL;
        double v = strtod(b, &e);
        if (e && (*e == 'k' || *e == 'K')) v *= 1024.0;
        else if (e && (*e == 'm' || *e == 'M')) v *= 1048576.0;
        else if (e && (*e == 'g' || *e == 'G')) v *= 1073741824.0;
        if (v > 0) t->budget = (size_t)v;
    }
    const char *sn = getenv("HDGL_SNAP");
    t->snap_on = !(sn && sn[0] == '0');
    store->_tier = t;
    return 0;
}

static void _tier_free(zchg_store_t *store) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (!t) return;
    free(t->slen);
    if (t->dig) for (uint32_t s = 0; s < store->strand_count; s++) { free(t->dig[s].dg); free(t->dig[s].ok); }
    free(t->dig);
    _blobs_free(t->in, t->nin);
    _blobs_free(t->out, t->nout);
    free(t);
    store->_tier = NULL;
}

/* ---- reader side of a shared store --------------------------------------- */
static zchg_store_record_t *_index_find_acq(zchg_store_record_t **index, uint32_t cap, uint64_t phi_addr) {
    if (!index || cap == 0) return NULL;
    uint32_t s = _slot(phi_addr, cap);
    for (uint32_t i = 0; i < cap; i++) {
        zchg_store_record_t *r = __atomic_load_n(&index[(s + i) & (cap - 1)], __ATOMIC_ACQUIRE);
        if (!r) return NULL;
        if (r->phi_addr == phi_addr) return r;
    }
    return NULL;
}

int zchg_store_get_copy(zchg_store_t *store, const char *key, char **json, size_t *len) {
    if (json) *json = NULL;
    if (len) *len = 0;
    if (!store || !key) return -1;
    uint64_t phi = zchg_compute_phi_tau(key, strlen(key));
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (!e) {                                              /* unshared: the plain path */
        zchg_store_record_t *r = zchg_store_get(store, key);
        if (!r) return 0;
        char *c = (char *)malloc(r->payload_len + 1);
        if (!c) return -1;
        memcpy(c, r->payload, r->payload_len); c[r->payload_len] = 0;
        if (json) *json = c; else free(c);
        if (len) *len = r->payload_len;
        return 1;
    }
    unsigned p = zchg_store_read_enter(store);
    int rc = 0;
    for (;;) {
        uint64_t s1 = atomic_load_explicit(&e->wseq, memory_order_acquire);
        if (s1 & 1) { _relax(); continue; }
        _zidx_t *ix = atomic_load_explicit(&e->cur, memory_order_acquire);
        zchg_store_record_t *r = _index_find_acq(ix->slot, ix->cap, phi);
        uint8_t del = r ? __atomic_load_n(&r->deleted, __ATOMIC_RELAXED) : 1;
        uint8_t tier = r ? __atomic_load_n(&r->tier, __ATOMIC_RELAXED) : 0;
        char *pp = r ? __atomic_load_n(&r->payload, __ATOMIC_RELAXED) : NULL;
        size_t pl = r ? __atomic_load_n(&r->payload_len, __ATOMIC_RELAXED) : 0;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&e->wseq, memory_order_relaxed) != s1) continue;
        if (!r || del) { rc = 0; break; }
        if (tier != ZCHG_TIER_HOT || !pp) { zchg_store_touch_slow(store, r); continue; }
        char *c = (char *)malloc(pl + 1);                  /* pp stays allocated until we leave */
        if (!c) { rc = -1; break; }
        memcpy(c, pp, pl); c[pl] = 0;
        if (json) *json = c; else free(c);
        if (len) *len = pl;
        rc = 1;
        break;
    }
    zchg_store_read_exit(store, p);
    return rc;
}

/* ---- small hooks the code above calls ------------------------------------ */
static void _ep_wlock(zchg_store_t *store) {
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (e) _spin_lock(&e->wlock);
}
static void _ep_wunlock(zchg_store_t *store) {
    _epoch_t *e = (_epoch_t *)store->_epoch;
    if (e) _spin_unlock(&e->wlock);
}
static void _tier_add_hot(zchg_store_t *store, size_t n) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (t) t->hot_bytes += n;
}
static uint64_t _tier_slen(zchg_store_t *store, uint32_t s) {
    _tier_t *t = (_tier_t *)store->_tier;
    return t ? t->slen[s] : 0;
}
static void _tier_after_boot(zchg_store_t *store, uint8_t **buf, const size_t *len) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (!t || !len) return;
    _seal_t *se = (_seal_t *)store->_seal;
    for (uint32_t s = 0; s < store->strand_count; s++) t->slen[s] = len[s];
    _dig_reset(t, store->strand_count);
    if (t->snap_on && !(se && se->bad))             /* the marks of what was just read and checked */
        for (uint32_t s = 0; s < store->strand_count; s++) if (buf && buf[s]) _dig_feed(t, s, buf[s], len[s]);
    t->fast = 0;
    t->dirty = 1;                                   /* a full open: the next close writes a snapshot */
}
static int _boot_fast(zchg_store_t *store) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (!t || !t->snap_on) return 0;
    const char *v = getenv("HDGL_VERIFY_ALL");
    if (v && *v && *v != '0') return 0;
    return _snap_try(store);
}
static void _close_checkpoint(zchg_store_t *store) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (t && t->snap_on && t->dirty && store->_wbuf && store->strand_fd) zchg_store_checkpoint(store);
}
void zchg_store_prefetch_type(zchg_store_t *store, const char *record_type) {
    if (!store || !record_type || !store->_tier) return;
    _type_list_t *tl = _type_list(store, record_type, 0);
    if (tl) _prefetch(store, tl);
}

/* every block of a whole strand read into memory that is not yet checked */
static int _check_blocks(zchg_store_t *store, uint32_t s, const uint8_t *buf, size_t len) {
    _tier_t *t = (_tier_t *)store->_tier;
    if (!t || !t->dig) return 0;
    _sdig_t *g = &t->dig[s];
    for (size_t b = 0; b < g->n && (b + 1) * _BLK <= len; b++) {
        if (g->ok[b]) continue;
        if (_blk_mark(&t->dk, s, b, buf + b * _BLK, _BLK) != g->dg[b]) { _dig_fail(store, s, b); return -1; }
        g->ok[b] = 1;
    }
    return 0;
}
