#ifndef LAT_AOT_V2_MODULE_LOADER_H
#define LAT_AOT_V2_MODULE_LOADER_H

#include "registry.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum LatAotModuleGuestCoverageV2 {
    LAT_AOT_GUEST_RANGES_COVERED,
    LAT_AOT_TB_OUTSIDE_GUEST_RANGES,
    LAT_AOT_PC_MAP_OUTSIDE_GUEST_RANGES,
} LatAotModuleGuestCoverageV2;

LatAotModuleGuestCoverageV2 lat_aot_v2_module_check_guest_ranges(
    const LatAotLoadedModuleV2 *module, uint64_t bias,
    const LatAotGuestRangeV2 *ranges, size_t count, bool use_verified_bounds);

int lat_aot_v2_module_open(const char *path,
                           const LatAotExpectedV2 *expected,
                           LatAotLoadedModuleV2 *module,
                           char *error, size_t error_size);
/* Takes ownership of fd, including on failure. */
int lat_aot_v2_module_open_fd(int fd, const LatAotExpectedV2 *expected,
                             LatAotLoadedModuleV2 *module,
                             char *error, size_t error_size);
/* As above, with an exact TB validation on this same pinned, immutable fd.
 * A descriptor not backed by this exact byte range is scanned normally.
 */
int lat_aot_v2_module_open_verified_tb_fd(
    int fd, const LatAotExpectedV2 *expected,
    const LatAotVerifiedTbRangeV2 *verified_tb, LatAotLoadedModuleV2 *module,
    char *error, size_t error_size);

const LatAotPeConfigV2 *lat_aot_v2_module_pe_config(
    const LatAotLoadedModuleV2 *module);

#endif
