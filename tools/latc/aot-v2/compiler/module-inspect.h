#ifndef LATC_AOT_V2_MODULE_INSPECT_H
#define LATC_AOT_V2_MODULE_INSPECT_H

#include "lat-aot-v2.h"
#include "lat-tb-key-set.h"

#include <stddef.h>
#include <stdint.h>

typedef struct LatAotModuleInfoV2 {
    LatAotNoteV2 note;
    uint64_t text_size;
    uint64_t tb_count;
    uint64_t pc_map_count;
    uint64_t guest_slot_records;
} LatAotModuleInfoV2;

#define LAT_SINGLE_REQUEST_SECTION ".lat.aot.requests"
#define LAT_SINGLE_CONFIG_SECTION ".lat.aot.config"

/* These inspectors validate requests even when published is NULL. */
int lat_aot_v2_module_inspect_single_fd(
    int fd, const LatAotExpectedV2 *expected, const uint8_t module_sha256[32],
    const uint8_t config_sha256[32], uint64_t sequence,
    LatAotModuleInfoV2 *info, LatTbKeySet *published,
    char *error, size_t error_size);
/* The caller attests the supplied digest belongs to this pinned fd. Only
 * a successful exact request check on this path returns a verified TB range.
 */
int lat_aot_v2_module_inspect_single_preverified_fd(
    int fd, const LatAotExpectedV2 *expected, const uint8_t module_sha256[32],
    const uint8_t verified_sha256[32], const uint8_t config_sha256[32],
    uint64_t sequence, LatAotModuleInfoV2 *info, LatTbKeySet *published,
    LatAotVerifiedTbRangeV2 *verified_tb, char *error, size_t error_size);
/* The writer obtains the digest from the same pinned, validated module. */
int lat_aot_v2_module_inspect_single_candidate_fd(
    int fd, const LatAotExpectedV2 *expected, const uint8_t config_sha256[32],
    uint64_t sequence, LatAotModuleInfoV2 *info, LatTbKeySet *published,
    uint8_t module_sha256[32], char *error, size_t error_size);

int lat_aot_v2_module_inspect_file(const char *path,
                                   LatAotModuleInfoV2 *info,
                                   char *error, size_t error_size);

int lat_aot_v2_module_validate_tbset_fd(int fd, const char *tbset_path,
                                       char *error, size_t error_size);
int lat_aot_v2_module_validate_tbset_file(const char *path,
                                          const char *tbset_path,
                                          char *error,
                                          size_t error_size);
int lat_aot_v2_module_inspect_and_validate_tbset_file(
    const char *path, const char *tbset_path, LatAotModuleInfoV2 *info,
    char *error, size_t error_size);
int lat_aot_v2_module_missing_tbset_file(
    const char *path, const char *tbset_path, LatAotModuleInfoV2 *info,
    LatTbKeySet *missing, char *error, size_t error_size);

int lat_aot_v2_module_read_tbset_file(
    const char *path, LatAotModuleInfoV2 *info, LatTbKeySet *keys,
    char *error, size_t error_size);
int lat_aot_v2_module_validate_replacement_file(
    const char *previous, const char *replacement,
    char *error, size_t error_size);

#endif
