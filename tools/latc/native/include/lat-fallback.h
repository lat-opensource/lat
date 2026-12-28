#ifndef LATC_LAT_FALLBACK_H
#define LATC_LAT_FALLBACK_H

#include <stddef.h>
#include <stdint.h>

typedef struct LatX86StateV1 {
    uint64_t gpr[16];
    uint64_t rip;
    uint64_t rflags;
    uint64_t fs_base;
    uint64_t gs_base;
    uint32_t mxcsr;
    uint16_t fp_control;
    uint16_t fp_status;
    uint16_t fp_tag;
    uint16_t reserved;
    uint8_t st[8][16];
    uint8_t xmm[16][16];
    uint8_t tail_reserved[4];
} LatX86StateV1;

#endif
