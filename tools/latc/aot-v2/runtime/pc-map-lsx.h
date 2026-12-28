#ifndef LAT_AOT_PC_MAP_LSX_H
#define LAT_AOT_PC_MAP_LSX_H

#include <stdbool.h>

#include "module-loader.h"

/* Scan an even number of entries. Leave the input bounds unchanged on failure. */
bool lat_aot_compact_pc_map_lsx(const LatAotPcMapCompactV1 *maps, size_t count,
                               uint64_t text_size, uint64_t *previous_host_end,
                               LatAotRvaBoundsV2 *rvas);

#endif
