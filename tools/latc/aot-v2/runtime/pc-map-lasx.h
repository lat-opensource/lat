#ifndef LAT_AOT_PC_MAP_LASX_H
#define LAT_AOT_PC_MAP_LASX_H

#include <stdbool.h>

#include "module-loader.h"

/* Scan a multiple of four entries; leave both outputs unchanged on failure. */
bool lat_aot_split_pc_map_lasx(const LatAotPcMapHostV1 *host,
                               const uint32_t *guest_rvas, size_t count,
                               uint64_t text_size, uint64_t *previous_host_end,
                               LatAotRvaBoundsV2 *bounds);

#endif
