/* hdgl_phimix.c - the keyed mix, on the substrate alone (hdgl_substrate.h) */
#include "hdgl_phimix.h"
#include "hdgl_substrate.h"

static void len_in(hdgl_sub_t *u, size_t n) {
    uint8_t l[8];
    for (int k = 0; k < 8; k++) l[k] = (uint8_t)((uint64_t)n >> (8 * k));
    hdgl_sub_absorb(u, l, 8);
}

void hdgl_phimix2(const void *key, size_t klen, const void *d1, size_t l1, const void *d2, size_t l2,
                  uint8_t *out, size_t olen) {
    hdgl_sub_t u;
    hdgl_sub_reset(&u);
    len_in(&u, klen);
    hdgl_sub_absorb(&u, key, klen);
    hdgl_sub_absorb(&u, d1, l1);
    hdgl_sub_absorb(&u, d2, l2);
    len_in(&u, l1 + l2);
    hdgl_sub_squeeze(&u, out, olen);
}

void hdgl_phimix(const void *key, size_t klen, const void *data, size_t dlen, uint8_t *out, size_t olen) {
    hdgl_phimix2(key, klen, data, dlen, "", 0, out, olen);
}

/* hdgl_phimix2 over many inputs that share the key and the length of d1
 * (frames of one store): the key is taken in once, and four inputs at a time
 * step through their words side by side. Each input's steps are exactly the
 * ones hdgl_phimix2 takes, so every output is the same; the four chains are
 * independent, which lets the CPU overlap them. */
#define P61M ((1ULL << 61) - 1ULL)
static inline uint64_t m_red61(__uint128_t x) {
    uint64_t r = (uint64_t)(x & P61M) + (uint64_t)(x >> 61);
    r = (r & P61M) + (r >> 61);
    return r >= P61M ? r - P61M : r;
}
static inline uint64_t m_fold61(uint64_t x) {
    uint64_t r = (x & P61M) + (x >> 61);
    return r >= P61M ? r - P61M : r;
}
static inline uint32_t m_le32(const uint8_t *q) { return (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24; }
#define M_STEP(a, b, s, w) do { \
    a += (uint64_t)(w) + 1; { uint64_t na = a + b; b = a; a = na; } \
    s = m_fold61(s + (a & P61M) + (b & P61M)); \
    s = m_red61((__uint128_t)s * s + P61M - 2ULL); \
    { uint64_t na = a + b; b = a; a = na; } } while (0)

/* nw whole words of four inputs, side by side */
static void absorb4(hdgl_sub_t *u, const uint8_t *const *q, size_t nw) {
    uint64_t a0 = u[0].a, b0 = u[0].b, s0 = u[0].s, a1 = u[1].a, b1 = u[1].b, s1 = u[1].s;
    uint64_t a2 = u[2].a, b2 = u[2].b, s2 = u[2].s, a3 = u[3].a, b3 = u[3].b, s3 = u[3].s;
    const uint8_t *q0 = q[0], *q1 = q[1], *q2 = q[2], *q3 = q[3];
    for (size_t w = 0; w < nw; w++) {
        size_t o = 4 * w;
        M_STEP(a0, b0, s0, m_le32(q0 + o)); M_STEP(a1, b1, s1, m_le32(q1 + o));
        M_STEP(a2, b2, s2, m_le32(q2 + o)); M_STEP(a3, b3, s3, m_le32(q3 + o));
    }
    u[0].a = a0; u[0].b = b0; u[0].s = s0; u[1].a = a1; u[1].b = b1; u[1].s = s1;
    u[2].a = a2; u[2].b = b2; u[2].s = s2; u[3].a = a3; u[3].b = b3; u[3].s = s3;
    for (int k = 0; k < 4; k++) u[k].steps += 2 * (uint64_t)nw;
}

void hdgl_phimix2_many(const void *key, size_t klen, size_t count,
                       const uint8_t *const *d1, size_t l1,
                       const uint8_t *const *d2, const size_t *l2,
                       uint8_t *const *out, size_t olen) {
    hdgl_sub_t base;
    hdgl_sub_reset(&base);
    len_in(&base, klen);
    hdgl_sub_absorb(&base, key, klen);
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        hdgl_sub_t u[4] = { base, base, base, base };
        absorb4(u, &d1[i], l1 / 4);
        if (l1 % 4) for (int k = 0; k < 4; k++) hdgl_sub_absorb(&u[k], d1[i + k] + (l1 & ~(size_t)3), l1 % 4);
        size_t common = l2[i];
        for (int k = 1; k < 4; k++) if (l2[i + k] < common) common = l2[i + k];
        common /= 4;
        absorb4(u, &d2[i], common);
        for (int k = 0; k < 4; k++) {
            hdgl_sub_absorb(&u[k], d2[i + k] + 4 * common, l2[i + k] - 4 * common);
            len_in(&u[k], l1 + l2[i + k]);
            hdgl_sub_squeeze(&u[k], out[i + k], olen);
        }
    }
    for (; i < count; i++) {
        hdgl_sub_t u = base;
        hdgl_sub_absorb(&u, d1[i], l1);
        hdgl_sub_absorb(&u, d2[i], l2[i]);
        len_in(&u, l1 + l2[i]);
        hdgl_sub_squeeze(&u, out[i], olen);
    }
}
