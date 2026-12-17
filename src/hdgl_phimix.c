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
