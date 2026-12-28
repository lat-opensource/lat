#ifndef LATC_CFG_TIMING_H
#define LATC_CFG_TIMING_H

#include <glib.h>
#include <stdio.h>
#include <unistd.h>

static inline gint64 latc_cfg_timing_start(void)
{
    return g_strcmp0(g_getenv("LATC_COMPILE_TIMING"), "1") == 0 ?
        g_get_monotonic_time() : 0;
}

static inline gint64 latc_cfg_timing_elapsed(gint64 start)
{
    return start ? g_get_monotonic_time() - start : 0;
}

static inline void latc_cfg_timing_report(const char *source, const char *role,
                                         const char *mode, gint64 elapsed_us)
{
    fprintf(stderr, "latc: cfg_analysis source=%s mode=%s elapsed_ms=%"
            G_GINT64_FORMAT " role=%s pid=%ld\n",
            source, mode, elapsed_us / 1000, role, (long)getpid());
}

#endif
