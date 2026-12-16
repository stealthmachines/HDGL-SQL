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

void hdgl_sub_absorb(hdgl_sub_t *u, const void *p, size_t n) {
    const uint8_t *q = p;
    for (size_t o = 0; o < n; o += 4) {
        uint64_t w = 0;
        for (size_t k = 0; k < 4 && o + k < n; k++) w += (uint64_t)q[o + k] << (8 * k);
        u->a += w + 1;                                   /* the word, plus the step it takes */
        hdgl_sub_scale(u);
        u->s = (u->s + (u->a & P61) + (u->b & P61)) % P61;   /* the ring enters the tower */
        hdgl_sub_air(u);
        hdgl_sub_scale(u);
    }
}

void hdgl_sub_squeeze(hdgl_sub_t *u, uint8_t *out, size_t n) {
    for (size_t o = 0; o < n; o += 7) {
        hdgl_sub_scale(u);
        u->s = (u->s + (u->a & P61)) % P61;
        hdgl_sub_air(u);
        for (size_t k = 0; k < 7 && o + k < n; k++) out[o + k] = (uint8_t)(u->s >> (8 * k));
    }
}
