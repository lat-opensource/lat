/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "lat-file-digest.h"
#include "blake3/blake3.h"

#include <stdbool.h>
#include <string.h>

struct LatFileDigest {
    blake3_hasher state;
    uint8_t bytes[LAT_FILE_DIGEST_SIZE];
    char hex[2 * LAT_FILE_DIGEST_SIZE + 1];
    bool finished;
};

LatFileDigest *lat_file_digest_new(void)
{
    LatFileDigest *hash = g_new0(LatFileDigest, 1);
    blake3_hasher_init(&hash->state);
    return hash;
}

void lat_file_digest_free(LatFileDigest *hash)
{
    g_free(hash);
}

void lat_file_digest_update(LatFileDigest *hash, const void *data, size_t size)
{
    g_assert(!hash->finished);
    blake3_hasher_update(&hash->state, data, size);
}

static void finalize(LatFileDigest *hash)
{
    if (!hash->finished) {
        blake3_hasher_finalize(&hash->state, hash->bytes, sizeof(hash->bytes));
        hash->finished = true;
    }
}

void lat_file_digest_get_bytes(LatFileDigest *hash,
                               uint8_t digest[LAT_FILE_DIGEST_SIZE])
{
    finalize(hash);
    memcpy(digest, hash->bytes, sizeof(hash->bytes));
}

void lat_file_digest_get(LatFileDigest *hash, uint8_t *digest, gsize *size)
{
    g_assert(*size >= LAT_FILE_DIGEST_SIZE);
    lat_file_digest_get_bytes(hash, digest);
    *size = LAT_FILE_DIGEST_SIZE;
}

const char *lat_file_digest_get_hex(LatFileDigest *hash)
{
    static const char digits[] = "0123456789abcdef";
    finalize(hash);
    for (size_t i = 0; i < sizeof(hash->bytes); i++) {
        hash->hex[2 * i] = digits[hash->bytes[i] >> 4];
        hash->hex[2 * i + 1] = digits[hash->bytes[i] & 15];
    }
    return hash->hex;
}

void lat_file_digest_bytes(const void *data, size_t size,
                           uint8_t digest[LAT_FILE_DIGEST_SIZE])
{
    blake3_hasher state;
    blake3_hasher_init(&state);
    blake3_hasher_update(&state, data, size);
    blake3_hasher_finalize(&state, digest, LAT_FILE_DIGEST_SIZE);
}

char *lat_file_digest_hex(const void *data, size_t size)
{
    g_autoptr(LatFileDigest) hash = lat_file_digest_new();
    lat_file_digest_update(hash, data, size);
    return g_strdup(lat_file_digest_get_hex(hash));
}
