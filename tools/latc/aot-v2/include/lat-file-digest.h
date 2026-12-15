#ifndef LAT_FILE_DIGEST_H
#define LAT_FILE_DIGEST_H

#include <glib.h>
#include <stdint.h>

#define LAT_FILE_DIGEST_SIZE 32
#define LAT_FILE_DIGEST_SUFFIX ".blake3_256"

typedef struct LatFileDigest LatFileDigest;

LatFileDigest *lat_file_digest_new(void);
void lat_file_digest_free(LatFileDigest *hash);
void lat_file_digest_update(LatFileDigest *hash, const void *data, size_t size);
void lat_file_digest_get_bytes(LatFileDigest *hash,
                               uint8_t digest[LAT_FILE_DIGEST_SIZE]);
void lat_file_digest_get(LatFileDigest *hash, uint8_t *digest, gsize *size);
const char *lat_file_digest_get_hex(LatFileDigest *hash);
void lat_file_digest_bytes(const void *data, size_t size,
                           uint8_t digest[LAT_FILE_DIGEST_SIZE]);
char *lat_file_digest_hex(const void *data, size_t size);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatFileDigest, lat_file_digest_free)

#endif
