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
