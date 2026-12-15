#ifndef LAT_SINGLE_CURRENT_H
#define LAT_SINGLE_CURRENT_H

#include <stddef.h>
#include <stdint.h>

#define LAT_SINGLE_CURRENT_MODULE_SIZE 133
#define LAT_PE_PREPARATION_MIN_SIZE (64 * 1024 * 1024)
#define LAT_PE_PREPARATION_HINT_PREFIX "hint-"

typedef struct LatSingleCurrent {
    char module[LAT_SINGLE_CURRENT_MODULE_SIZE];
    uint8_t build_id[32];
    uint8_t config_sha256[32];
    uint8_t module_sha256[32];
    uint64_t sequence;
} LatSingleCurrent;

/* The source identity is supplied by the caller and repeated in the file. */
char *lat_single_current_encode(const uint8_t source[32],
                                const LatSingleCurrent *current);
int lat_single_current_decode(const char *data, size_t size,
                              const uint8_t source[32],
                              LatSingleCurrent *current);
/* Return 1 for an absent current, -1 for unreadable or invalid, 0 for valid. */
int lat_single_current_read(int directory_fd, const uint8_t source[32],
                            LatSingleCurrent *current);
/* Open the selected owned, immutable module without following a symlink. */
int lat_single_current_open_module(int directory_fd, const uint8_t source[32],
                                   const LatSingleCurrent *current);

#endif
