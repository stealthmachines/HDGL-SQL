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
    size_t   *pend;     /* v0.3: offsets of staged frames still to be signed */
    size_t    npend, pcap;
} _strand_wbuf_t;

/* ----------------------------------------------------------------------------
 * v0.3 deferred signing. Inside a batch, frames are staged unsigned and
 * signed together just before they are written. Each frame's signature
 * depends only on that frame and the secret, so the frames of a batch are
 * signed on several cores at once (POSIX threads from the C library).
 * HDGL_SIGN_THREADS=1 turns the extra threads off.
 * ------------------------------------------------------------------------- */
#include <pthread.h>

typedef struct { uint8_t *frame; } _sign_job_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  go, done;
    pthread_t      *th;
    int             nth, quit;
    unsigned        gen;
    _sign_job_t    *jobs;
    size_t          njobs, next, finished;
    const char     *secret;
    size_t          slen;
} _sign_pool_t;

/* sign n frames in place (each the same as _sign_one: digest over the header
 * up to the signature field and the payload, signature field = 20-byte digest
 * then zeros), several side by side */
static void _sign_frames(uint8_t *const *f, size_t n, const char *secret, size_t slen) {
    enum { CH = 64 };
    const uint8_t *d1[CH], *d2[CH]; size_t l2[CH]; uint8_t *out[CH];
    for (size_t i = 0; i < n; i += CH) {
        size_t m = n - i < CH ? n - i : CH;
        for (size_t k = 0; k < m; k++) {
            uint8_t *fr = f[i + k];
            uint32_t pl; memcpy(&pl, fr + offsetof(zchg_frame_header_t, payload_len), sizeof pl);
            d1[k] = fr; d2[k] = fr + sizeof(zchg_frame_header_t); l2[k] = pl;
            out[k] = fr + offsetof(zchg_frame_header_t, hmac);
            memset(out[k], 0, sizeof(((zchg_frame_header_t *)0)->hmac));
        }
        hdgl_phimix2_many(secret, slen, m, d1, offsetof(zchg_frame_header_t, hmac), d2, l2, out, 20);
    }
}
static void _sign_wb(_strand_wbuf_t *wb, const char *secret, size_t slen) {
    enum { CH = 64 };
    uint8_t *f[CH];
    for (size_t i = 0; i < wb->npend; i += CH) {
        size_t m = wb->npend - i < CH ? wb->npend - i : CH;
        for (size_t k = 0; k < m; k++) f[k] = wb->data + wb->pend[i + k];
        _sign_frames(f, m, secret, slen);
    }
    wb->npend = 0;
}

static void _pool_work(_sign_pool_t *p) {
    for (;;) {
        pthread_mutex_lock(&p->mu);
        if (p->next >= p->njobs) { pthread_mutex_unlock(&p->mu); return; }
        size_t i = p->next, end = p->next + 16 < p->njobs ? p->next + 16 : p->njobs;   /* runs of 16 frames */
        p->next = end;
        const char *secret = p->secret; size_t slen = p->slen;
        pthread_mutex_unlock(&p->mu);
        { uint8_t *f[16]; for (size_t k = i; k < end; k++) f[k - i] = p->jobs[k].frame; _sign_frames(f, end - i, secret, slen); }
        pthread_mutex_lock(&p->mu);
        p->finished += end - i;
        if (p->finished >= p->njobs) pthread_cond_broadcast(&p->done);
        pthread_mutex_unlock(&p->mu);
    }
}

static void *_pool_main(void *arg) {
    _sign_pool_t *p = (_sign_pool_t *)arg;
    unsigned seen = 0;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (!p->quit && p->gen == seen) pthread_cond_wait(&p->go, &p->mu);
        if (p->quit) { pthread_mutex_unlock(&p->mu); return NULL; }
        seen = p->gen;
        pthread_mutex_unlock(&p->mu);
        _pool_work(p);
    }
}

static _sign_pool_t *_pool_get(zchg_store_t *store) {
    if (store->_pool) return (_sign_pool_t *)store->_pool;
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    const char *env = getenv("HDGL_SIGN_THREADS");
    if (env && *env) n = atol(env);
    if (n > 8) n = 8;
    if (n < 2) return NULL;
    _sign_pool_t *p = (_sign_pool_t *)calloc(1, sizeof *p);
    if (!p) return NULL;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->go, NULL);
    pthread_cond_init(&p->done, NULL);
    p->th = (pthread_t *)calloc((size_t)n - 1, sizeof(pthread_t));
    if (!p->th) { free(p); return NULL; }
    for (long i = 0; i < n - 1; i++)
        if (pthread_create(&p->th[p->nth], NULL, _pool_main, p) == 0) p->nth++;
    store->_pool = p;
    return p;
}

static void _pool_free(zchg_store_t *store) {
    _sign_pool_t *p = (_sign_pool_t *)store->_pool;
    if (!p) return;
    pthread_mutex_lock(&p->mu); p->quit = 1; pthread_cond_broadcast(&p->go); pthread_mutex_unlock(&p->mu);
    for (int i = 0; i < p->nth; i++) pthread_join(p->th[i], NULL);
    pthread_mutex_destroy(&p->mu); pthread_cond_destroy(&p->go); pthread_cond_destroy(&p->done);
    free(p->th); free(p->jobs); free(p);
    store->_pool = NULL;
}

/* sign every staged frame of every strand (in parallel when it pays) */
static void _sign_staged(zchg_store_t *store) {
    _strand_wbuf_t *wb = (_strand_wbuf_t *)store->_wbuf;
    if (!wb) return;
    size_t total = 0;
    for (uint32_t s = 0; s < store->strand_count; s++) total += wb[s].npend;
    if (total == 0) return;
    _sign_pool_t *p = total >= 1024 ? _pool_get(store) : NULL;   /* small batches: waking threads costs more than it saves */
    if (!p) {
        for (uint32_t s = 0; s < store->strand_count; s++) {
            _sign_wb(&wb[s], store->cluster_secret, store->secret_len);
        }
        return;
    }
    _sign_job_t *jobs = (_sign_job_t *)realloc(p->jobs, sizeof(_sign_job_t) * total);
    if (!jobs) {   /* no memory for the job list: sign here */
        for (uint32_t s = 0; s < store->strand_count; s++) {
            _sign_wb(&wb[s], store->cluster_secret, store->secret_len);
        }
        return;
    }
    p->jobs = jobs;
    size_t j = 0;
    for (uint32_t s = 0; s < store->strand_count; s++) {
        for (size_t k = 0; k < wb[s].npend; k++) jobs[j++].frame = wb[s].data + wb[s].pend[k];
        wb[s].npend = 0;
    }
    pthread_mutex_lock(&p->mu);
    p->njobs = total; p->next = 0; p->finished = 0;
    p->secret = store->cluster_secret; p->slen = store->secret_len;
    p->gen++;
    pthread_cond_broadcast(&p->go);
    pthread_mutex_unlock(&p->mu);
    _pool_work(p);                       /* this thread signs too */
    pthread_mutex_lock(&p->mu);
    while (p->finished < p->njobs) pthread_cond_wait(&p->done, &p->mu);
    p->njobs = 0;
    pthread_mutex_unlock(&p->mu);
}

static void _sign_staged_one(zchg_store_t *store, _strand_wbuf_t *wb) {
    _sign_wb(wb, store->cluster_secret, store->secret_len);
}

static int _wbuf_flush(int strand_fd, _strand_wbuf_t *wb) {
    if (wb->len == 0) return 0;
    if (lseek(strand_fd, 0, SEEK_END) < 0) return -1;
    ssize_t nw = write(strand_fd, wb->data, wb->len);
    int ok = (nw == (ssize_t)wb->len) ? 0 : -1;
    wb->len   = 0;
    wb->count = 0;
    return ok;
}

/* make room for one frame of `need` bytes at the end of the strand buffer and
 * return where it goes (the caller fills it in place: no extra copy) */
static uint8_t *_wbuf_reserve(zchg_store_t *store, int strand_fd, _strand_wbuf_t *wb, size_t need, int stage) {
    if (wb->len + need > wb->cap) {
        size_t new_cap = wb->cap ? wb->cap * 2 : 4096;
        while (new_cap < wb->len + need) new_cap *= 2;
        if (new_cap > WBUF_MAX_BYTES && wb->len > 0) {
            _sign_staged_one(store, wb);
            if (_wbuf_flush(strand_fd, wb) != 0) return NULL;
            new_cap = wb->cap >= need ? wb->cap : need * 2;
        }
        if (new_cap != wb->cap) {
            uint8_t *p = (uint8_t *)realloc(wb->data, new_cap);
            if (!p) return NULL;
            wb->data = p;
            wb->cap  = new_cap;
        }
    }
    if (stage) {
        if (wb->npend == wb->pcap) {
            size_t nc = wb->pcap ? wb->pcap * 2 : 64;
            size_t *np = (size_t *)realloc(wb->pend, nc * sizeof(size_t));
            if (!np) return NULL;
            wb->pend = np; wb->pcap = nc;
        }
        wb->pend[wb->npend++] = wb->len;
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

static void _boot_scan_strand(zchg_store_t *store, uint32_t strand_id, int fd) {
    if (lseek(fd, 0, SEEK_SET) < 0) return;

    size_t  hdr_size = sizeof(zchg_frame_header_t);
    uint8_t hdr_buf[sizeof(zchg_frame_header_t)];
    uint64_t frame_count = 0;

    for (;;) {
        ssize_t nr = read(fd, hdr_buf, hdr_size);
        if (nr == 0) break;
        if (nr != (ssize_t)hdr_size) break;

        zchg_frame_header_t hdr;
        memcpy(&hdr, hdr_buf, hdr_size);

        if (hdr.version != zchg_FRAME_VERSION || hdr.type != ZCHG_FRAME_STORE) {
            if (hdr.payload_len > 0 && hdr.payload_len < zchg_FRAME_MAX_PAYLOAD)
                lseek(fd, (off_t)hdr.payload_len, SEEK_CUR);
            continue;
        }

        if (hdr.payload_len == 0 || hdr.payload_len > zchg_FRAME_MAX_PAYLOAD)
            continue;

        uint8_t *payload_buf = (uint8_t *)malloc(hdr.payload_len);
        if (!payload_buf) break;

        nr = read(fd, payload_buf, hdr.payload_len);
        if (nr != (ssize_t)hdr.payload_len) { free(payload_buf); break; }

        /* Verify the frame signature */
        zchg_frame_t frame;
        memset(&frame, 0, sizeof(frame));
        frame.header      = hdr;
        frame.payload     = payload_buf;
        frame.payload_len = hdr.payload_len;

        if (store->cluster_secret && store->secret_len > 0) {
            if (zchg_hmac_verify_frame(&frame, store->cluster_secret,
                                       store->secret_len) != 0) {
                free(payload_buf);
                continue;
            }
        }

        frame_count++;

        char    rec_type[ZCHG_STORE_TYPE_MAX + 1];
        char    rec_ref[ZCHG_STORE_REF_LEN];
        char   *rec_key      = NULL;
        int     rec_tomb     = 0;
        char   *rec_json     = NULL;
        size_t  rec_json_len = 0;

        if (_decode_payload(payload_buf, hdr.payload_len,
                            rec_type, rec_ref, &rec_key, &rec_tomb,
                            &rec_json, &rec_json_len) != 0) {
            free(payload_buf);
            continue;
        }
        free(payload_buf);

        uint64_t phi_addr  = _ADDR_JOIN(hdr.authority_ep, hdr.source_ip);
        double   authority = _FP_TO_W(hdr.reserved);

        _index_apply(store, strand_id, phi_addr, rec_type, rec_ref, rec_key, rec_tomb,
                     rec_json, rec_json_len, hdr.timestamp, authority, 1);
    }

    store->strands[strand_id].frame_count += frame_count;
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

    /* Boot scan */
    for (uint32_t s = 0; s < strand_count; s++) {
        _boot_scan_strand(store, s, store->strand_fd[s]);
    }

    /* Boot summary (set HDGL_QUIET=1 to silence) */
    if (getenv("HDGL_QUIET")) return 0;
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
        _sign_staged(store);
        for (uint32_t s = 0; s < store->strand_count; s++) {
            if (store->strand_fd[s] > 0)
                _wbuf_flush(store->strand_fd[s], &wbuf[s]);
        }
        for (uint32_t s = 0; s < store->strand_count; s++) {
            if (wbuf[s].data) { free(wbuf[s].data); wbuf[s].data = NULL; }
            free(wbuf[s].pend); wbuf[s].pend = NULL; wbuf[s].npend = wbuf[s].pcap = 0;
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

    _pool_free(store);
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
    _strand_wbuf_t *wbuf = (_strand_wbuf_t *)store->_wbuf;
    _sign_staged(store);
    int rc = 0;
    for (uint32_t s = 0; s < store->strand_count; s++) {
        if (store->strand_fd[s] > 0)
            if (_wbuf_flush(store->strand_fd[s], &wbuf[s]) != 0) rc = -1;
    }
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
    int      fd       = store->strand_fd[strand];
    _strand_wbuf_t *wbuf = &((_strand_wbuf_t *)store->_wbuf)[strand];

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
    int signing = store->cluster_secret && store->secret_len > 0;
    int stage   = signing && store->batch > 0;          /* signed at batch end, on several cores */
    uint8_t *at = _wbuf_reserve(store, fd, wbuf, sizeof(zchg_frame_header_t) + enc_len, stage);
    if (!at) _PF_FAIL(ZCHG_ERR);
    uint8_t *enc = at + sizeof(zchg_frame_header_t), *q = enc;
    *q++ = (uint8_t)(type_len | 0x80 | (tomb ? 0x40 : 0));
    if (type_len) { memcpy(q, record_type, type_len); q += type_len; }
    *q++ = (uint8_t)ref_len;
    if (ref_len) { memcpy(q, lattice_ref, ref_len); q += ref_len; }
    *q++ = (uint8_t)(key_len & 0xFF); *q++ = (uint8_t)(key_len >> 8);
    memcpy(q, key, key_len); q += key_len;
    if (payload_len) memcpy(q, payload, payload_len);

    /* Build frame */
    zchg_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.header.version      = zchg_FRAME_VERSION;
    frame.header.type         = ZCHG_FRAME_STORE;
    frame.header.strand_id    = (uint8_t)(strand & 0xFF);
    frame.header.reserved     = _W_TO_FP(new_w);
    frame.header.authority_ep = _ADDR_LO(phi_addr);
    frame.header.source_ip    = _ADDR_HI(phi_addr);
    frame.header.payload_len  = (uint32_t)enc_len;
    frame.header.timestamp    = _now_ms();
    frame.payload             = enc;
    frame.payload_len         = enc_len;

    if (signing && !stage)
        zchg_hmac_sign_frame(&frame, store->cluster_secret, store->secret_len);
    memcpy(at, &frame.header, sizeof(frame.header));

    int rc;
    if (store->batch == 0 && wbuf->count >= WBUF_FLUSH_COUNT && _wbuf_flush(fd, wbuf) != 0) _PF_FAIL(ZCHG_ERR);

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
                      jcopy, payload_len, frame.header.timestamp, new_w, 0);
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
    for (uint32_t s = s0; s < s1; s++) {
        int fd = store->strand_fd[s];
        off_t off = 0;
        zchg_frame_header_t hdr;
        for (;;) {
            if (pread(fd, &hdr, sizeof hdr, off) != (ssize_t)sizeof hdr) break;
            off += (off_t)sizeof hdr;
            if (hdr.payload_len > zchg_FRAME_MAX_PAYLOAD) break;
            if (hdr.version != zchg_FRAME_VERSION || hdr.type != ZCHG_FRAME_STORE ||
                hdr.payload_len == 0) { off += hdr.payload_len; continue; }
            uint64_t phi = _ADDR_JOIN(hdr.authority_ep, hdr.source_ip);
            if (phi_filter && phi != phi_filter) { off += hdr.payload_len; continue; }
            uint8_t *buf = (uint8_t *)malloc(hdr.payload_len);
            if (!buf) return -1;
            if (pread(fd, buf, hdr.payload_len, off) != (ssize_t)hdr.payload_len) { free(buf); break; }
            off += hdr.payload_len;
            if (store->cluster_secret && store->secret_len > 0) {
                zchg_frame_t f; memset(&f, 0, sizeof f);
                f.header = hdr; f.payload = buf; f.payload_len = hdr.payload_len;
                if (zchg_hmac_verify_frame(&f, store->cluster_secret, store->secret_len) != 0) { free(buf); continue; }
            }
            zchg_store_record_t r; memset(&r, 0, sizeof r);
            int tomb = 0;
            if (_decode_payload(buf, hdr.payload_len, r.record_type, r.lattice_ref,
                                &r.key, &tomb, &r.payload, &r.payload_len) != 0) { free(buf); continue; }
            free(buf);
            if (!type_filter || strncmp(r.record_type, type_filter, ZCHG_STORE_TYPE_MAX) == 0) {
                r.phi_addr = phi; r.strand_id = s; r.deleted = (uint8_t)tomb;
                r.authority_w = _FP_TO_W(hdr.reserved); r.last_ts = hdr.timestamp;
                cb(&r, user);
            }
            free(r.key); free(r.payload);
        }
    }
    return 0;
}

void zchg_store_batch_begin(zchg_store_t *store) { if (store) store->batch++; }

int zchg_store_batch_end(zchg_store_t *store) {
    if (!store || store->batch == 0) return -1;
    if (--store->batch == 0) return zchg_store_flush(store);
    return 0;
}
