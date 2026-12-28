#include <lasxintrin.h>
#include <lsxintrin.h>

#include "pc-map-lasx.h"

typedef uint64_t PcMapVec __attribute__((vector_size(32)));
typedef uint32_t RvaVec __attribute__((vector_size(16)));

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "LASX PC map layout");

bool lat_aot_split_pc_map_lasx(const LatAotPcMapHostV1 *host,
                               const uint32_t *guest_rvas, size_t count,
                               uint64_t text_size, uint64_t *previous_host_end,
                               LatAotRvaBoundsV2 *bounds)
{
    const PcMapVec zero = {0};
    const __m128i z = __lsx_vldi(0);
    __m128i low = __lsx_vreplgr2vr_w((uint32_t)bounds->first);
    __m128i high = __lsx_vreplgr2vr_w((uint32_t)bounds->last);
    __m128i bad_rva = z;
    PcMapVec prior = (PcMapVec)__lasx_xvreplgr2vr_d(*previous_host_end);
    const PcMapVec limit = (PcMapVec)__lasx_xvreplgr2vr_d(text_size);
    PcMapVec bad = zero;
    for (size_t i = 0; i < count; i += 4) {
        __m128i rv = __lsx_vld((void *)(guest_rvas + i), 0);
        PcMapVec packed = (PcMapVec)__lasx_xvld((void *)(host + i), 0);
        PcMapVec begin = packed & UINT32_MAX;
        PcMapVec size = (packed >> 32) & UINT16_MAX;
        PcMapVec end = begin + size;
        /* Compare each start to the immediately preceding end, across vectors. */
        PcMapVec before = __builtin_shufflevector(end, prior, 7, 0, 1, 2);
        bad |= (PcMapVec)((size == zero) | (end > limit) | (begin < before));
        prior = end;
        bad_rva = __lsx_vor_v(bad_rva, __lsx_vseq_w(rv, z));
        low = __lsx_vmin_wu(low, rv);
        high = __lsx_vmax_wu(high, rv);
    }
    if ((bad[0] | bad[1] | bad[2] | bad[3]) ||
        __lsx_vpickve2gr_du(bad_rva, 0) || __lsx_vpickve2gr_du(bad_rva, 1)) {
        return false;
    }
    for (size_t i = 0; i < 4; ++i) {
        uint32_t rv_min = ((RvaVec)low)[i];
        uint32_t rv_max = ((RvaVec)high)[i];
        if (rv_min < bounds->first) {
            bounds->first = rv_min;
        }
        if (rv_max > bounds->last) {
            bounds->last = rv_max;
        }
    }
    *previous_host_end = prior[3];
    return true;
}
