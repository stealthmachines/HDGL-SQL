/*
 * hdgl_phimix.h - the keyed mix of the zchg:// / hdgl:// carrier, on the substrate alone (hdgl_substrate.h):
 * only from the lattice's own pieces: the Lucas trace s -> s^2 - 2 mod
 * p = 2^61-1 (from s = 3) and the golden phase floor(2^64 / phi).
 *
 * Every 4-byte word of key, then data, is weighted by its golden phase
 * (i+1) * floor(2^64/phi) mod p and folded into s, which takes one trace
 * step per word; the output is read off further trace steps, 7 bytes a
 * step. It replaces HMAC-SHA256 here. Plainly: it is a digital checksum
 * keyed by a shared secret, not a cryptographic hash.
 */
#ifndef HDGL_PHIMIX_H
#define HDGL_PHIMIX_H

#include <stddef.h>
#include <stdint.h>

void hdgl_phimix(const void *key, size_t klen, const void *data, size_t dlen, uint8_t *out, size_t olen);

/* the same over two pieces of data, as if joined */
void hdgl_phimix2(const void *key, size_t klen, const void *d1, size_t l1, const void *d2, size_t l2,
                  uint8_t *out, size_t olen);

/* the same as hdgl_phimix2 on count inputs with one key and one d1 length,
 * computed side by side (identical outputs, more of them per second) */
void hdgl_phimix2_many(const void *key, size_t klen, size_t count,
                       const uint8_t *const *d1, size_t l1,
                       const uint8_t *const *d2, const size_t *l2,
                       uint8_t *const *out, size_t olen);

#endif
