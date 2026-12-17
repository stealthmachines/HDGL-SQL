/* hdgl_substrate.c - see include/hdgl_substrate.h */
#include "hdgl_substrate.h"
#include <string.h>

#define P61 ((1ULL << 61) - 1ULL)

static inline uint64_t red61(__uint128_t x) {            /* 2^61 = 1 (mod p): fold, no division */
    uint64_t r = (uint64_t)(x & P61) + (uint64_t)(x >> 61);
    r = (r & P61) + (r >> 61);
    return r >= P61 ? r - P61 : r;
}

void hdgl_sub_scale(hdgl_sub_t *u) { uint64_t na = u->a + u->b; u->b = u->a; u->a = na; u->steps++; }
void hdgl_sub_unscale(hdgl_sub_t *u) { uint64_t pb = u->a - u->b; u->a = u->b; u->b = pb; u->steps--; }

void hdgl_sub_air(hdgl_sub_t *u) { u->s = red61((__uint128_t)u->s * u->s + P61 - 2ULL); }

void hdgl_sub_reset(hdgl_sub_t *u) {
    u->a = 1; u->b = 0; u->steps = 0;                    /* the unit */
    for (int i = 0; i < 3; i++) hdgl_sub_scale(u);       /* (1,0) -> (1,1) -> (2,1) -> (3,2) */
    u->s = u->a;                                         /* L2 = 3: the tower's seed, read off the ring */
    u->a = 1; u->b = 0; u->steps = 0;
}

/* x mod (2^61 - 1) for x < 2^63, by folding (2^61 = 1 mod p): the same value as x % p */
static inline uint64_t fold61(uint64_t x) {
    uint64_t r = (x & P61) + (x >> 61);
    return r >= P61 ? r - P61 : r;
}

static inline uint32_t le32(uint32_t x) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap32(x);
#else
    return x;
#endif
}

static inline void absorb_word(hdgl_sub_t *u, uint64_t w) {
    u->a += w + 1;                                       /* the word, plus the step it takes */
    hdgl_sub_scale(u);
    u->s = fold61(u->s + (u->a & P61) + (u->b & P61));   /* the ring enters the tower */
    hdgl_sub_air(u);
    hdgl_sub_scale(u);
}

void hdgl_sub_absorb(hdgl_sub_t *u, const void *p, size_t n) {
    /* The same steps as absorb_word, with Omega and the tower held in locals
     * so they stay in registers across the data (a byte pointer may alias u). */
    const uint8_t *q = p;
    uint64_t a = u->a, b = u->b, s = u->s;
    size_t o = 0, words = n / 4;
    for (size_t w = 0; w < words; w++, o += 4) {
        uint32_t x; memcpy(&x, q + o, 4);                /* whole 4-byte words, little end */
        uint64_t wv = (uint64_t)le32(x);
        a += wv + 1;                                     /* the word, plus the step it takes */
        { uint64_t na = a + b; b = a; a = na; }          /* SCALE_PHI */
        s = fold61(s + (a & P61) + (b & P61));           /* the ring enters the tower */
        s = red61((__uint128_t)s * s + P61 - 2ULL);      /* AIR */
        { uint64_t na = a + b; b = a; a = na; }          /* SCALE_PHI */
    }
    u->a = a; u->b = b; u->s = s; u->steps += 2 * (uint64_t)words;
    if (o < n) {                                         /* the zero-padded tail */
        uint64_t w = 0;
        for (size_t k = 0; o + k < n; k++) w |= (uint64_t)q[o + k] << (8 * k);
        absorb_word(u, w);
    }
}

void hdgl_sub_squeeze(hdgl_sub_t *u, uint8_t *out, size_t n) {
    for (size_t o = 0; o < n; o += 7) {
        hdgl_sub_scale(u);
        u->s = fold61(u->s + (u->a & P61));
        hdgl_sub_air(u);
        for (size_t k = 0; k < 7 && o + k < n; k++) out[o + k] = (uint8_t)(u->s >> (8 * k));
    }
}

/* Four registers taking nw whole words each, side by side: each register
 * takes exactly the steps hdgl_sub_absorb takes on its own words; the four
 * chains are independent, so the CPU overlaps them. */
#define SB_STEP(a, b, s, w) do { \
    a += (uint64_t)(w) + 1; { uint64_t na = a + b; b = a; a = na; } \
    s = fold61(s + (a & P61) + (b & P61)); \
    s = red61((__uint128_t)s * s + P61 - 2ULL); \
    { uint64_t na = a + b; b = a; a = na; } } while (0)
static inline uint32_t ld32(const uint8_t *q) { return (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24; }
void hdgl_sub_absorb4(hdgl_sub_t *u, const uint8_t *const *q, size_t nw) {
    uint64_t a0 = u[0].a, b0 = u[0].b, s0 = u[0].s, a1 = u[1].a, b1 = u[1].b, s1 = u[1].s;
    uint64_t a2 = u[2].a, b2 = u[2].b, s2 = u[2].s, a3 = u[3].a, b3 = u[3].b, s3 = u[3].s;
    const uint8_t *q0 = q[0], *q1 = q[1], *q2 = q[2], *q3 = q[3];
    for (size_t w = 0; w < nw; w++) {
        size_t o = 4 * w;
        SB_STEP(a0, b0, s0, ld32(q0 + o)); SB_STEP(a1, b1, s1, ld32(q1 + o));
        SB_STEP(a2, b2, s2, ld32(q2 + o)); SB_STEP(a3, b3, s3, ld32(q3 + o));
    }
    u[0].a = a0; u[0].b = b0; u[0].s = s0; u[1].a = a1; u[1].b = b1; u[1].s = s1;
    u[2].a = a2; u[2].b = b2; u[2].s = s2; u[3].a = a3; u[3].b = b3; u[3].s = s3;
    for (int k = 0; k < 4; k++) u[k].steps += 2 * (uint64_t)nw;
}

/* Four registers squeezed side by side: the same steps as hdgl_sub_squeeze
 * on each, n bytes from each into out + n*k */
void hdgl_sub_squeeze4(hdgl_sub_t *u, uint8_t *out, size_t n) {
    uint64_t a[4], b[4], s[4];
    for (int k = 0; k < 4; k++) { a[k] = u[k].a; b[k] = u[k].b; s[k] = u[k].s; }
    for (size_t o = 0; o < n; o += 7) {
        for (int k = 0; k < 4; k++) {
            uint64_t na = a[k] + b[k]; b[k] = a[k]; a[k] = na;            /* SCALE_PHI */
            s[k] = fold61(s[k] + (a[k] & P61));
            s[k] = red61((__uint128_t)s[k] * s[k] + P61 - 2ULL);          /* AIR */
            for (size_t j = 0; j < 7 && o + j < n; j++) out[n * k + o + j] = (uint8_t)(s[k] >> (8 * j));
        }
    }
    for (int k = 0; k < 4; k++) { u[k].a = a[k]; u[k].b = b[k]; u[k].s = s[k]; u[k].steps += (n + 6) / 7; }
}
