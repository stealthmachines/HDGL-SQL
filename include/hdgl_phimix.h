/*
 * hdgl_phimix.h - the keyed mix: the Z[phi] ladder mod 2^64, multiply-free
 *
 * The state is a pair (a, b) standing for a*phi + b in Z[phi], every word
 * wrapping mod 2^64. phi is carried, never computed: the rule phi^2 = phi + 1
 * gives the step, and there is no multiply anywhere (add, xor, rotate):
 *
 *   SCALE_PHI  (a, b) -> (a + b, a)           (a*phi + b) * phi, pure addition
 *   FOLD       b ^= ROTL(a,21); a += ROTL(b,13) + k; b ^= ROTL(a,34); a += b
 *              the nonlinear turn (carries against xor), rotations Fibonacci
 *
 * and the key pair (k0, k1). No prime, no tower, no multiply, no literal
 * constants: the key schedule starts at the unit (1, 0) and takes 64
 * SCALE_PHI steps.
 *
 *   key        (k0, k1) from the secret
 *   chain      one running pair per strand: init from (k0, k1, strand), one
 *              step per 4-byte word (little end, the last word zero-padded),
 *              finalized with the byte length into a 128-bit digest (d0, d1)
 *   seal       two coupled pairs take each strand's (d0, d1, length, index),
 *              then an Even-Mansour key sandwich; 20 bytes out
 *
 * Plainly: a digital checksum keyed by a shared secret, built from the ladder
 * and add-rotate-xor. It has had no outside cryptanalysis.
 */
#ifndef HDGL_PHIMIX_H
#define HDGL_PHIMIX_H

#include <stddef.h>
#include <stdint.h>

typedef struct { uint64_t k0, k1; } hdgl_phimix_key_t;

typedef struct {
    uint64_t a, b;              /* the strand's ring pair */
    uint8_t  part[4];           /* bytes of an unfinished word */
    uint32_t np;
} hdgl_phimix_chain_t;

typedef struct {
    uint64_t s0, s1, s2, s3;    /* two coupled ring pairs */
    uint64_t i;                 /* strands taken in */
} hdgl_phimix_seal_t;

void hdgl_phimix_key(hdgl_phimix_key_t *K, const void *secret, size_t secret_len);

void hdgl_phimix_chain_init(hdgl_phimix_chain_t *c, const hdgl_phimix_key_t *K, uint64_t strand_id);
void hdgl_phimix_chain_feed(hdgl_phimix_chain_t *c, const hdgl_phimix_key_t *K, const void *p, size_t n);
/* the zero-padded last word (if any), then the length: (d0, d1). c unchanged */
void hdgl_phimix_chain_final(const hdgl_phimix_chain_t *c, const hdgl_phimix_key_t *K, uint64_t byte_len,
                             uint64_t d[2]);

void hdgl_phimix_seal_begin(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, uint64_t generation);
void hdgl_phimix_seal_rounds(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, int rounds);
void hdgl_phimix_seal_strand(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, const uint64_t d[2],
                             uint64_t byte_len);
void hdgl_phimix_seal_end(hdgl_phimix_seal_t *S, const hdgl_phimix_key_t *K, uint8_t out[20]);

/* one piece (or two, as if joined) of data under a secret: key, one chain
 * (strand 0), one seal (generation 0); up to 20 bytes out */
void hdgl_phimix(const void *key, size_t klen, const void *data, size_t dlen, uint8_t *out, size_t olen);
void hdgl_phimix2(const void *key, size_t klen, const void *d1, size_t l1, const void *d2, size_t l2,
                  uint8_t *out, size_t olen);

#endif
