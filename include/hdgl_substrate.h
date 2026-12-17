/*
 * hdgl_substrate.h - the HDGL substrate as the protocol's only machine
 * (forum.zchg.org/t/1039/17, "Iterative Operator Emergence").
 *
 * One register Omega, one axiom x^2 = x + 1, one fixed point phi. Omega
 * holds a ring pair (a, b) = a*phi + b in Z[phi]; the operators emerge
 * from it in the post's order and nothing else is used:
 *   Cycle 4  SCALE_PHI   (a, b) -> (a + b, a)       pure addition and a swap
 *            unscale     (a, b) -> (b, a - b)       its exact inverse (STEP_S)
 *   Cycle 5  CLOCK       the parity of the steps taken (the norm's -1, +1)
 *   tower    AIR         s -> s^2 - 2 mod 2^61 - 1   (the Lucas doubling the
 *                        Tafel posts add to the ring: the one nonlinear step)
 * No literal constants: the seed of the tower is read off the ring itself
 * (the Lucas number L2 = F1 + F3 = 3 after three SCALE_PHI steps from
 * (1, 0)), and nothing is multiplied by a golden number.
 *
 * Used here as a keyed mix: key words, then data words, are added into Omega,
 * which steps after each word; the tower takes in Omega and squares. Plainly
 * said: a digital checksum keyed by a shared secret, built only from the
 * lattice's own operators. It is not a cryptographic hash.
 */
#ifndef HDGL_SUBSTRATE_H
#define HDGL_SUBSTRATE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t a, b;          /* Omega: a*phi + b, wrapping in 2^64 */
    uint64_t s;             /* the tower, mod 2^61 - 1 */
    uint64_t steps;         /* the CLOCK: its parity is the norm's sign */
} hdgl_sub_t;

void hdgl_sub_reset(hdgl_sub_t *u);                 /* AXIOM: Omega at the unit, the tower at its seed */
void hdgl_sub_scale(hdgl_sub_t *u);                 /* SCALE_PHI */
void hdgl_sub_unscale(hdgl_sub_t *u);               /* STEP_S */
void hdgl_sub_air(hdgl_sub_t *u);                   /* tower step */
void hdgl_sub_absorb(hdgl_sub_t *u, const void *p, size_t n);   /* 4-byte words, little end, zero-padded */
void hdgl_sub_squeeze(hdgl_sub_t *u, uint8_t *out, size_t n);
void hdgl_sub_absorb4(hdgl_sub_t *u, const uint8_t *const *q, size_t nw);   /* four registers, nw whole words each, side by side */
void hdgl_sub_squeeze4(hdgl_sub_t *u, uint8_t *out, size_t n);          /* four registers squeezed side by side, n bytes each */

#endif
