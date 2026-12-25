/*
 * Sony ILCE-6700 machines: SHA-256 of a buffer as a hex string, for the picture and log receipts.
 * QEMU's crypto library uses the CPU's SHA instructions; GLib's portable code takes 7 times as long, which was 7 to
 * 15 % of the AP's host time after the shooting screen is up. The caller frees the result with g_free().
 */
#ifndef A6700_SHA_H
#define A6700_SHA_H

#include "crypto/hash.h"

static inline char *a6700_sha256_hex(const void *data, size_t len)
{
    char *hex = NULL;

    if (qcrypto_hash_digest(QCRYPTO_HASH_ALGO_SHA256, data, len, &hex, NULL) < 0) {
        hex = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, len);
    }
    return hex;
}

#endif /* A6700_SHA_H */
