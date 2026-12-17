/* hdgl_phimix.c - the keyed mix, pure Z[phi] / 2^64: see include/hdgl_phimix.h */
#include "hdgl_phimix.h"
#include <string.h>

#define ROTL64(x, r) (((x) << (r)) | ((x) >> (64 - (r))))

/* (a*phi + b) * phi = (a + b)*phi + a */
#define SCALE_PHI(a, b) do { uint64_t na_ = (a) + (b); (b) = (a); (a) = na_; } while (0)

/* FOLD: the ladder's nonlinear turn, multiply-free. Add and xor do not
 * commute (the carries), and the rotations, all Fibonacci numbers, bring
 * the high bits back down. Without it the ladder alone is linear: an edit
 * of +d, -d, -d to three words in a row leaves the pair unchanged, a forgery
 * without the key. */
#define FOLD(a, b, k) do { (b) ^= ROTL64(a, 21); (a) += ROTL64(b, 13) + (k); \
    (b) ^= ROTL64(a, 34); (a) += (b); } while (0)

/* one 4-byte word into a strand's pair */
#define PM_WORD(a, b, k1, w) do { (a) ^= (uint64_t)(w); SCALE_PHI(a, b); FOLD(a, b, k1); } while (0)

static inline uint64_t ld64(const uint8_t *p) {
    uint64_t v = 0;
    for (int k = 7; k >= 0; k--) v = v << 8 | p[k];
    return v;
}
static inline uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void hdgl_phimix_key(hdgl_phimix_key_t *K, const void *secret, size_t secret_len) {
    const uint8_t *s = secret;
    uint64_t k0 = 1, k1 = 0;                            /* the unit */
    for (int i = 0; i < 64; i++) SCALE_PHI(k0, k1);     /* the Fibonacci basis */
    k0 ^= (uint64_t)secret_len;
    size_t o = 0;
    while (o < secret_len) {
        uint64_t w;
        if (secret_len - o >= 8) { w = ld64(s + o); o += 8; }
        else {                                          /* the last, partial word: zero-padded, the length's low byte on top */
            uint8_t t[8] = { 0 };
            memcpy(t, s + o, secret_len - o);
            t[7] = (uint8_t)(secret_len & 0xFF);
            w = ld64(t); o = secret_len;
        }
        k0 ^= w;
        SCALE_PHI(k0, k1);
        FOLD(k0, k1, 0);
        SCALE_PHI(k0, k1);
    }
    for (int r = 0; r < 8; r++) {
        SCALE_PHI(k0, k1);
        FOLD(k0, k1, (uint64_t)r);
    }
    K->k0 = k0; K->k1 = k1;
}

void hdgl_phimix_chain_init(hdgl_phimix_chain_t *c, const hdgl_phimix_key_t *K, uint64_t strand_id) {
    uint64_t a = K->k0 ^ strand_id, b = K->k1 + strand_id;
    for (int r = 0; r < 4; r++) {
        SCALE_PHI(a, b);
        FOLD(a, b, K->k0);
    }
    c->a = a; c->b = b; c->np = 0;
}

void hdgl_phimix_chain_feed(hdgl_phimix_chain_t *c, const hdgl_phimix_key_t *K, const void *p, size_t n) {
    const uint8_t *q = p;
    uint64_t a = c->a, b = c->b, k1 = K->k1;
    if (c->np) {
        while (c->np < 4 && n) { c->part[c->np++] = *q++; n--; }
        if (c->np < 4) return;
        PM_WORD(a, b, k1, ld32(c->part));
        c->np = 0;
    }
    size_t words = n / 4;
    for (size_t i = 0; i < words; i++, q += 4) PM_WORD(a, b, k1, ld32(q));
    for (size_t k = 0; k < n - 4 * words; k++) c->part[c->np++] = q[k];
    c->a = a; c->b = b;
}

void hdgl_phimix_chain_final(const hdgl_phimix_chain_t *c, const hdgl_phimix_key_t *K, uint64_t byte_len,
                             uint64_t d[2]) {
    uint64_t a = c->a, b = c->b;
    if (c->np) {                                        /* the zero-padded last word */
        uint8_t t[4] = { 0 };
        memcpy(t, c->part, c->np);
        PM_WORD(a, b, K->k1, ld32(t));
    }
    uint64_t fa = a ^ K->k0 ^ byte_len, fb = b ^ K->k1;
    for (int r = 0; r < 6; r++) {
        SCALE_PHI(fa, fb);
        FOLD(fa, fb, (uint64_t)r);
    }
    d[0] = fa ^ K->k0;
    d[1] = fb ^ K->k1;
}

void hdgl_phimix_seal_begin(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, uint64_t generation) {
    S->s0 = K->k0 ^ generation; S->s1 = K->k1;
    SCALE_PHI(S->s0, S->s1);
    S->s2 = S->s0 ^ K->k1; S->s3 = S->s1 ^ K->k0;
    S->i = 0;
}

void hdgl_phimix_seal_rounds(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, int rounds) {
    uint64_t s0 = S->s0, s1 = S->s1, s2 = S->s2, s3 = S->s3;
    for (int r = 0; r < rounds; r++) {
        SCALE_PHI(s0, s1);
        SCALE_PHI(s2, s3);
        FOLD(s0, s3, K->k0);                            /* the pairs cross */
        FOLD(s2, s1, K->k1);
    }
    S->s0 = s0; S->s1 = s1; S->s2 = s2; S->s3 = s3;
}

void hdgl_phimix_seal_strand(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, const uint64_t d[2],
                             uint64_t byte_len) {
    S->s0 ^= d[0] ^ byte_len;
    S->s1 ^= d[1] ^ S->i;
    hdgl_phimix_seal_rounds(S, K, 4);
    S->i++;
}

void hdgl_phimix_seal_end(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, uint8_t out[20]) {
    S->s0 ^= K->k0; S->s1 ^= K->k1; S->s2 ^= K->k0; S->s3 ^= K->k1;   /* Even-Mansour */
    hdgl_phimix_seal_rounds(S, K, 8);
    S->s0 ^= K->k0; S->s1 ^= K->k1; S->s2 ^= K->k0;
    for (int k = 0; k < 8; k++) out[k] = (uint8_t)(S->s0 >> (8 * k));
    for (int k = 0; k < 8; k++) out[8 + k] = (uint8_t)(S->s1 >> (8 * k));
    for (int k = 0; k < 4; k++) out[16 + k] = (uint8_t)(S->s2 >> (8 * k));
}

void hdgl_phimix2(const void *key, size_t klen, const void *d1, size_t l1, const void *d2, size_t l2,
                  uint8_t *out, size_t olen) {
    hdgl_phimix_key_t K;
    hdgl_phimix_chain_t c;
    hdgl_phimix_seal_t S;
    uint64_t d[2];
    uint8_t o[20];
    hdgl_phimix_key(&K, key, klen);
    hdgl_phimix_chain_init(&c, &K, 0);
    if (l1) hdgl_phimix_chain_feed(&c, &K, d1, l1);
    if (l2) hdgl_phimix_chain_feed(&c, &K, d2, l2);
    hdgl_phimix_chain_final(&c, &K, (uint64_t)l1 + (uint64_t)l2, d);
    hdgl_phimix_seal_begin(&S, &K, 0);
    hdgl_phimix_seal_strand(&S, &K, d, (uint64_t)l1 + (uint64_t)l2);
    hdgl_phimix_seal_end(&S, &K, o);
    memcpy(out, o, olen < 20 ? olen : 20);
}

void hdgl_phimix(const void *key, size_t klen, const void *data, size_t dlen, uint8_t *out, size_t olen) {
    hdgl_phimix2(key, klen, data, dlen, "", 0, out, olen);
}
