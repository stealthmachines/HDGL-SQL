/*
 * zchg_frame.c - Binary Frame Serialization & Deserialization
 *
 * ZCHG frame format: 52-byte header + payload
 * - Version + Type + Strand ID + Reserved
 * - Authority endpoint + Source IP + Payload length + Timestamp
 * - phi-mix signature (20 bytes in header + validation), see hdgl_phimix.h
 * - Binary encoding for performance (83% reduction vs JSON)
 */

#include "zchg_core.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <arpa/inet.h>

/* ============================================================================
 * Frame Serialization
 * ============================================================================ */

int zchg_frame_serialize(zchg_frame_t *frame, uint8_t **out_buf, size_t *out_len) {
    if (!frame || !out_buf || !out_len) return -1;

    /* Total size: header + payload */
    size_t total_size = zchg_FRAME_HEADER_SIZE + frame->payload_len;

    uint8_t *buf = (uint8_t *)malloc(total_size);
    if (!buf) return -1;

    /* Copy header (already packed) */
    memcpy(buf, &frame->header, zchg_FRAME_HEADER_SIZE);

    /* Copy payload */
    if (frame->payload && frame->payload_len > 0) {
        memcpy(buf + zchg_FRAME_HEADER_SIZE, frame->payload, frame->payload_len);
    }

    *out_buf = buf;
    *out_len = total_size;

    return 0;
}

int zchg_frame_deserialize(uint8_t *buf, size_t len, zchg_frame_t *out_frame) {
    if (!buf || len < zchg_FRAME_HEADER_SIZE || !out_frame) return -1;

    /* Copy header */
    memcpy(&out_frame->header, buf, zchg_FRAME_HEADER_SIZE);

    /* Validate payload length */
    if (out_frame->header.payload_len > zchg_FRAME_MAX_PAYLOAD) return -1;
    if (zchg_FRAME_HEADER_SIZE + out_frame->header.payload_len != len) return -1;

    /* Allocate and copy payload */
    if (out_frame->header.payload_len > 0) {
        out_frame->payload = (uint8_t *)malloc(out_frame->header.payload_len);
        if (!out_frame->payload) return -1;

        memcpy(out_frame->payload, buf + zchg_FRAME_HEADER_SIZE, out_frame->header.payload_len);
    } else {
        out_frame->payload = NULL;
    }

    out_frame->payload_len = out_frame->header.payload_len;
    out_frame->created_at = time(NULL);

    return 0;
}

/* ============================================================================
 * Frame Pool (Object Reuse)
 * ============================================================================ */

zchg_frame_t* zchg_frame_alloc(zchg_frame_pool_t *pool) {
    if (!pool) return NULL;

    /* Find available frame in pool */
    for (uint32_t i = 0; i < zchg_FRAME_POOL_SIZE; i++) {
        if (!pool->in_use[i]) {
            pool->in_use[i] = 1;
            pool->reused_count++;
            return &pool->frames[i];
        }
    }

    /* Pool exhausted (shouldn't happen in practice with proper sizing) */
    return NULL;
}

void zchg_frame_free(zchg_frame_pool_t *pool, zchg_frame_t *frame) {
    if (!pool || !frame) return;

    /* Find frame in pool */
    for (uint32_t i = 0; i < zchg_FRAME_POOL_SIZE; i++) {
        if (&pool->frames[i] == frame) {
            pool->in_use[i] = 0;
            /* Clear payload if allocated */
            if (frame->payload) {
                free(frame->payload);
                frame->payload = NULL;
            }
            frame->payload_len = 0;
            return;
        }
    }
}

/* ============================================================================
 * Signing & verification with the lattice's phi-mix (v0.3)
 * ============================================================================
 * v0.3 drops OpenSSL. The 20-byte signature is hdgl_phimix2 over the header
 * (up to the signature field) and the payload, keyed by the cluster secret:
 * the same keyed mix ZCHG-hole uses (include/hdgl_phimix.h). Plainly: a
 * digital checksum keyed by a shared secret, built from the HDGL substrate's
 * own operators, not a cryptographic hash. */

#include "hdgl_phimix.h"

int zchg_hmac_sign_frame(zchg_frame_t *frame, const char *secret, size_t secret_len) {
    if (!frame || !secret || secret_len == 0) return -1;
    uint8_t digest[20];
    hdgl_phimix2(secret, secret_len, &frame->header, offsetof(zchg_frame_header_t, hmac),
                 frame->payload, (frame->payload && frame->payload_len > 0) ? frame->payload_len : 0,
                 digest, sizeof digest);
    memcpy(frame->header.hmac, digest, sizeof digest);
    return 0;
}

int zchg_hmac_verify_frame(zchg_frame_t *frame, const char *secret, size_t secret_len) {
    if (!frame || !secret || secret_len == 0) return -1;
    uint8_t expected[20];
    memcpy(expected, frame->header.hmac, 20);
    zchg_frame_t t = *frame;
    memset(t.header.hmac, 0, 20);
    if (zchg_hmac_sign_frame(&t, secret, secret_len) != 0) return -1;
    uint8_t diff = 0;
    for (int i = 0; i < 20; i++) diff |= (uint8_t)(expected[i] ^ t.header.hmac[i]);
    return diff == 0 ? 0 : -1;
}

/* ============================================================================
 * Timestamp Validation (Replay Protection)
 * ============================================================================ */

int zchg_timestamp_is_valid(uint64_t timestamp) {
    uint64_t now = (uint64_t)time(NULL) * 1000;  /* Convert to milliseconds */
    int64_t diff = (int64_t)(now - timestamp);

    /* Accept timestamps within ±30 seconds */
    if (diff < 0) diff = -diff;
    return (diff <= zchg_REPLAY_WINDOW_SEC * 1000) ? 1 : 0;
}
