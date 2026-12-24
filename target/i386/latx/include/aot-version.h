/*
 * SPDX-FileCopyrightText: 2026 LAT Project Authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef LATX_AOT_VERSION_H
#define LATX_AOT_VERSION_H

#include "latx-version.h"
#include "latx-aot-build-id.h"

#ifdef CONFIG_LATX_DEBUG
#define AOT_BUILD_FLAVOR "debug"
#else
#define AOT_BUILD_FLAVOR "release"
#endif

#define AOT_VERSION \
    "Version: " LATX_VERSION "-" AOT_BUILD_FLAVOR "-" LATX_AOT_BUILD_ID

#ifdef CONFIG_LATX_AOT
#include <stdio.h>
#include "latx-options.h"

/* Only options that change the contract of cached code belong here. */
#define AOT_FAST_JMPCACHE_HASH (1u << 0)
#define AOT_FPUTAG             (1u << 1)
#define AOT_ROUNDING_OPT       (1u << 2)
#define AOT_CVT_OPT            (1u << 3)
#define AOT_CLOSE_PARALLEL     (1u << 4)
#define AOT_MONITOR_SHARED_MEM (1u << 5)
#define AOT_ENABLE_LASX        (1u << 6)
#define AOT_FAST_ATOMIC        (1u << 7)
#define AOT_FOOTER_SIZE sizeof(AOT_VERSION "-rt00000000")

static inline void aot_cache_footer(char footer[AOT_FOOTER_SIZE])
{
    unsigned int features =
        (option_fast_jmpcache_hash ? AOT_FAST_JMPCACHE_HASH : 0) |
        (option_fputag ? AOT_FPUTAG : 0) |
        (option_set_rounding_opt ? AOT_ROUNDING_OPT : 0) |
        (option_cvt_opt ? AOT_CVT_OPT : 0) |
        (close_latx_parallel ? AOT_CLOSE_PARALLEL : 0) |
        (option_monitor_shared_mem ? AOT_MONITOR_SHARED_MEM : 0) |
        (option_enable_lasx ? AOT_ENABLE_LASX : 0) |
        (option_fast_atomic ? AOT_FAST_ATOMIC : 0);

    snprintf(footer, AOT_FOOTER_SIZE, "%s-rt%08x", AOT_VERSION, features);
}
#endif

#endif
