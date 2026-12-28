#include "qemu/osdep.h"
#include "qemu.h"
#include "latc-aot-runtime.h"

#include "auto-config.h"
#include "latc-aot-provider.h"
#include "latc-aot-v2-runner.h"

#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool runtime_initialized;
static bool strict_aot;
static bool strict_program_aot;
static char *stats_output_pattern;
static bool stat_pretranslation_disabled;
static uint64_t stat_runtime_tb_gen_calls;
static uint64_t stat_runtime_first_pc;
static uint64_t stat_runtime_tb_gen_attempts;
static uint64_t stat_runtime_program_tb_gen_calls;
static uint64_t stat_runtime_system_tb_gen_calls;
static uint64_t stat_runtime_program_tb_gen_attempts;
static uint64_t stat_runtime_system_tb_gen_attempts;
static uint64_t stat_runtime_file_tb_gen_calls;
static uint64_t stat_runtime_nonfile_tb_gen_calls;
static uint64_t stat_runtime_file_tb_gen_attempts;
static uint64_t stat_runtime_nonfile_tb_gen_attempts;
static uint32_t stat_runtime_first_cflags;

void latc_aot_runtime_init(void)
{
    if (runtime_initialized) {
        return;
    }
    runtime_initialized = true;
    strict_aot = getenv("LATC_STRICT_AOT") != NULL;
    strict_program_aot = getenv("LATC_STRICT_PROGRAM_AOT") != NULL;
    stat_pretranslation_disabled = getenv("LATC_DISABLE_PRETRANSLATE") != NULL;
    const char *stats = getenv("LATC_STATS_OUT");
    stats_output_pattern = stats && *stats ? g_strdup(stats) : NULL;
    unsetenv("LATC_STATS_OUT");
}

static char *expand_pid_path(const char *pattern)
{
    GString *path = g_string_new(NULL);
    char pid[32];
    snprintf(pid, sizeof(pid), "%ld", (long)getpid());
    for (const char *p = pattern; *p; p++) {
        if (p[0] == '%' && p[1] == 'p') {
            g_string_append(path, pid);
            p++;
        } else {
            g_string_append_c(path, *p);
        }
    }
    return g_string_free(path, false);
}

static void write_stats(void)
{
    const char *stats_pattern = stats_output_pattern;
    if (!stats_pattern || !*stats_pattern) {
        return;
    }
    char *stats_path = expand_pid_path(stats_pattern);
    FILE *stats = fopen(stats_path, "w");
    if (!stats) {
        g_free(stats_path);
        return;
    }
    fprintf(stats, "{\"pid\":%ld,\"cfg_tbs\":0,\"selected_tbs\":0,"
            "\"pretranslated\":0,\"continuation_tbs\":0,"
            "\"edge_target_tbs\":0,\"failed\":0,"
            "\"same_extent\":0,\"shorter_than_cfg\":0,"
            "\"longer_than_cfg\":0,\"runtime_tb_gen_calls\":%llu,"
            "\"runtime_tb_gen_attempts\":%llu,"
            "\"runtime_program_tb_gen_calls\":%llu,"
            "\"runtime_system_tb_gen_calls\":%llu,"
            "\"runtime_program_tb_gen_attempts\":%llu,"
            "\"runtime_system_tb_gen_attempts\":%llu,"
            "\"runtime_file_tb_gen_calls\":%llu,"
            "\"runtime_nonfile_tb_gen_calls\":%llu,"
            "\"runtime_file_tb_gen_attempts\":%llu,"
            "\"runtime_nonfile_tb_gen_attempts\":%llu,"
            "\"runtime_first_pc\":%llu,\"runtime_first_cflags\":%u,"
            "\"pretranslation_disabled\":%s,\"aot_cache_hit\":false,"
            "\"bundle_verify_ns\":0,\"guest_extract_ns\":0,"
            "\"aot_prepare_ns\":0}\n",
            (long)getpid(),
            (unsigned long long)stat_runtime_tb_gen_calls,
            (unsigned long long)stat_runtime_tb_gen_attempts,
            (unsigned long long)stat_runtime_program_tb_gen_calls,
            (unsigned long long)stat_runtime_system_tb_gen_calls,
            (unsigned long long)stat_runtime_program_tb_gen_attempts,
            (unsigned long long)stat_runtime_system_tb_gen_attempts,
            (unsigned long long)stat_runtime_file_tb_gen_calls,
            (unsigned long long)stat_runtime_nonfile_tb_gen_calls,
            (unsigned long long)stat_runtime_file_tb_gen_attempts,
            (unsigned long long)stat_runtime_nonfile_tb_gen_attempts,
            (unsigned long long)stat_runtime_first_pc,
            stat_runtime_first_cflags,
            stat_pretranslation_disabled ? "true" : "false");
    fclose(stats);
    g_free(stats_path);
}

void latc_aot_runtime_flush_stats(void)
{
    write_stats();
}

static bool runtime_stats_enabled(void)
{
    return stats_output_pattern && *stats_output_pattern;
}

bool latc_aot_runtime_tracks_program(void)
{
    return strict_program_aot || strict_aot || runtime_stats_enabled();
}

bool latc_aot_runtime_program_pc(uint64_t guest_pc)
{
#ifdef PAGE_LATC_PROGRAM
    if (!latc_aot_provider_active()) {
        return page_get_flags(guest_pc) & PAGE_LATC_PROGRAM;
    }
#endif
    return latc_aot_provider_program_address(guest_pc);
}

void latc_aot_runtime_note_tb_attempt(uint64_t guest_pc, uint32_t cflags)
{
    if (!runtime_stats_enabled()) {
        return;
    }
    bool program_pc = latc_aot_runtime_program_pc(guest_pc);
    if (!stat_runtime_tb_gen_attempts) {
        stat_runtime_first_pc = guest_pc;
        stat_runtime_first_cflags = cflags;
    }
    stat_runtime_tb_gen_attempts++;
    if (program_pc) {
        stat_runtime_program_tb_gen_attempts++;
    } else {
        stat_runtime_system_tb_gen_attempts++;
    }
    if (latc_aot_v2_is_file_pc(guest_pc)) {
        stat_runtime_file_tb_gen_attempts++;
    } else {
        stat_runtime_nonfile_tb_gen_attempts++;
    }
    const char *profile_path = getenv("LATC_PROFILE_OUT");
    if (profile_path && *profile_path) {
        FILE *profile = fopen(profile_path, "a");
        if (profile) {
            fprintf(profile, "0x%llx 1\n", (unsigned long long)guest_pc);
            fclose(profile);
        }
    }
    write_stats();
}

void latc_aot_runtime_note_tb_generated(uint64_t guest_pc, uint32_t cflags,
                                        uint32_t guest_size)
{
    latc_aot_v2_trace_jit_generated(guest_pc, cflags, guest_size);
    bool program_pc = latc_aot_runtime_tracks_program() &&
                      latc_aot_runtime_program_pc(guest_pc);
    bool file_pc = latc_aot_v2_is_file_pc(guest_pc);
    if (file_pc && getenv("LATC_TRACE_GENERATED_KEY")) {
        fprintf(stderr,
                "latx: generated file TB pc=0x%llx pid=%d cflags=0x%x\n",
                (unsigned long long)guest_pc, getpid(), cflags);
    }
    const char *trace_pc = getenv("LATC_TRACE_TB_PC");
    uint64_t trace_target = trace_pc && *trace_pc ?
        strtoull(trace_pc, NULL, 0) : 0;
    const char *trace_mask_text = getenv("LATC_TRACE_TB_MASK");
    uint64_t trace_mask = trace_mask_text && *trace_mask_text ?
        strtoull(trace_mask_text, NULL, 0) : UINT64_MAX;
    if (trace_pc && *trace_pc &&
        (guest_pc & trace_mask) == (trace_target & trace_mask)) {
        void *frames[16];
        int count = backtrace(frames, 16);
        fprintf(stderr,
                "latc: tb-gen trace pc=0x%llx cflags=0x%x pid=%d frames=%d\n",
                (unsigned long long)guest_pc, cflags, getpid(), count);
        for (int i = 0; i < count; i++) {
            fprintf(stderr, "latc: tb-gen frame[%d]=%p\n", i, frames[i]);
        }
    }
    if (strict_aot || (program_pc && strict_program_aot)) {
        if (file_pc && getenv("LATX_AOT_V2_DUMP_STRICT_BYTES")) {
            const unsigned char *bytes = g2h_untagged(guest_pc);
            fprintf(stderr, "latx: strict bytes pid=%d pc=0x%llx data=",
                    getpid(), (unsigned long long)guest_pc);
            for (unsigned int i = 0; i < 16; i++) {
                fprintf(stderr, "%02x", bytes[i]);
            }
            fputc('\n', stderr);
        }
        if (getenv("LATX_AOT_V2_TRACE_STRICT_GENERATED")) {
            void *frames[16];
            int count = backtrace(frames, 16);
            fprintf(stderr,
                    "latx: strict generated trace pid=%d pc=0x%llx frames=%d\n",
                    getpid(), (unsigned long long)guest_pc, count);
            for (int i = 0; i < count; i++) {
                fprintf(stderr, "latx: strict generated frame[%d]=%p\n", i,
                        frames[i]);
            }
        }
        fprintf(stderr,
                "latc: strict AOT rejected generated JIT TB at 0x%llx "
                "cflags=0x%x file=%d program=%d pid=%d\n",
                (unsigned long long)guest_pc, cflags, file_pc, program_pc,
                getpid());
        _exit(125);
    }
    if (file_pc) {
        latc_aot_v2_note_jit_key(guest_pc, cflags);
    }
    if (!runtime_stats_enabled()) {
        return;
    }
    stat_runtime_tb_gen_calls++;
    if (program_pc) {
        stat_runtime_program_tb_gen_calls++;
    } else {
        stat_runtime_system_tb_gen_calls++;
    }
    if (file_pc) {
        stat_runtime_file_tb_gen_calls++;
    } else {
        stat_runtime_nonfile_tb_gen_calls++;
    }
    write_stats();
}
