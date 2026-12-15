#include <lsxintrin.h>

#include "pc-map-lsx.h"

_Static_assert(sizeof(LatAotPcMapCompactV1) == 16 &&
               offsetof(LatAotPcMapCompactV1, guest_rva) == 0 &&
               offsetof(LatAotPcMapCompactV1, host_offset_begin) == 8 &&
               offsetof(LatAotPcMapCompactV1, host_size) == 12 &&
               __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "LSX compact PC map layout");

bool lat_aot_compact_pc_map_lsx(const LatAotPcMapCompactV1 *maps, size_t count,
                               uint64_t text_size, uint64_t *previous_host_end,
                               LatAotRvaBoundsV2 *rvas)
{
    __m128i low = __lsx_vreplgr2vr_d(rvas->first);
    __m128i high = __lsx_vreplgr2vr_d(rvas->last);
    __m128i prior = __lsx_vreplgr2vr_d(*previous_host_end);
    const __m128i max = __lsx_vreplgr2vr_d(text_size);
    const __m128i zero = __lsx_vldi(0);
    __m128i bad = zero;
    for (size_t i = 0; i < count; i += 2) {
        __m128i a = __lsx_vld((void *)(maps + i), 0);
        __m128i b = __lsx_vld((void *)(maps + i), 16);
        __m128i rva = __lsx_vilvl_d(b, a);
        __m128i packed = __lsx_vilvh_d(b, a);
        __m128i begin = __lsx_vsrli_d(__lsx_vslli_d(packed, 32), 32);
        __m128i size = __lsx_vsrli_d(__lsx_vslli_d(packed, 16), 48);
        __m128i end = __lsx_vadd_d(begin, size);
        /* Compare each start to the end of its immediate predecessor. */
        __m128i before = __lsx_vilvl_d(end, prior);
        bad = __lsx_vor_v(bad, __lsx_vor_v(__lsx_vseq_d(rva, zero),
                                         __lsx_vseq_d(size, zero)));
        bad = __lsx_vor_v(bad, __lsx_vor_v(__lsx_vslt_du(max, end),
                                         __lsx_vslt_du(begin, before)));
        prior = __lsx_vilvh_d(end, end);
        low = __lsx_vmin_du(low, rva);
        high = __lsx_vmax_du(high, rva);
    }
    if (__lsx_vpickve2gr_du(bad, 0) | __lsx_vpickve2gr_du(bad, 1)) {
        return false;
    }
    low = __lsx_vmin_du(low, __lsx_vilvh_d(low, low));
    high = __lsx_vmax_du(high, __lsx_vilvh_d(high, high));
    rvas->first = __lsx_vpickve2gr_du(low, 0);
    rvas->last = __lsx_vpickve2gr_du(high, 0);
    *previous_host_end = __lsx_vpickve2gr_du(prior, 0);
    return true;
}
