/* Statistics snapshots for the Linux AOT v2 runner. */

static const char *module_state_name(LatAotV2ModuleState state)
{
    switch (state) {
    case LAT_AOT_V2_MODULE_REGISTERED: return "registered";
    case LAT_AOT_V2_MODULE_INACTIVE: return "inactive";
    case LAT_AOT_V2_MODULE_REJECTED: return "rejected";
    default: return "missing";
    }
}

static const char *invalidation_reason_name(LatcAotV2InvalidationReason reason)
{
    switch (reason) {
    case LATC_AOT_V2_INVALIDATE_UNMAP: return "unmap";
    case LATC_AOT_V2_INVALIDATE_MAP_FIXED: return "map-fixed";
    case LATC_AOT_V2_INVALIDATE_PROTECTION: return "protection";
    case LATC_AOT_V2_INVALIDATE_CODE_WRITE: return "code-write";
    default: return "unknown";
    }
}

static char *expand_stats_pid_path(const char *pattern)
{
    GString *path = g_string_new(NULL);

    for (const char *cursor = pattern; *cursor; cursor++) {
        if (cursor[0] == '%' && cursor[1] == 'p') {
            g_string_append_printf(path, "%ld", (long)getpid());
            cursor++;
        } else {
            g_string_append_c(path, *cursor);
        }
    }
    return g_string_free(path, false);
}

static uint64_t aot_lookup_totals(void)
{
    uint64_t elf = atomic_load_explicit(
        &unattributed_aot_lookups, memory_order_relaxed);
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats; stats = stats->next) {
        elf += atomic_load_explicit(&stats->aot_lookups,
                                    memory_order_relaxed);
    }
    return elf;
}

static void write_stats_snapshot(void)
{
    const char *pattern = getenv("LATX_AOT_V2_STATS_OUT");
    if (!pattern || !*pattern) return;
    char *path = expand_stats_pid_path(pattern);
    FILE *stats = fopen(path, "w");
    if (!stats) {
        g_free(path);
        return;
    }
    uint64_t lookups = aot_lookup_totals();
    fprintf(stats,
            "{\"pid\":%ld,\"direct_targets\":%llu,"
            "\"file_dispatch_misses\":%llu,"
            "\"nonfile_dispatch_misses\":%llu,"
            "\"compiler_submissions\":%llu,"
            "\"compiler_submission_failures\":%llu,"
            "\"compiler_submission_duplicates\":%llu,"
            "\"compiler_submission_throttled\":%llu,"
            "\"invalidated_instances\":%llu,"
            "\"revalidated_instances\":%llu,"
            "\"revalidation_failures\":%llu,"
            "\"jit_handoff_limits\":%llu,"
            "\"module_stats\":%zu,\"miss_tracking\":%d}\n",
            (long)getpid(),
            (unsigned long long)lookups,
            (unsigned long long)atomic_load(&file_dispatch_misses),
            (unsigned long long)atomic_load(&nonfile_dispatch_misses),
            (unsigned long long)atomic_load(&compiler_submissions),
            (unsigned long long)atomic_load(
                &compiler_submission_failures),
            (unsigned long long)atomic_load(
                &compiler_submission_duplicates),
            (unsigned long long)atomic_load(
                &compiler_submission_throttled),
            (unsigned long long)atomic_load(&invalidated_instances),
            (unsigned long long)atomic_load(&revalidated_instances),
            (unsigned long long)atomic_load(&revalidation_failures),
            (unsigned long long)atomic_load(&jit_handoff_limits),
            atomic_load_explicit(&module_stats_count, memory_order_acquire),
            dispatch_miss_tracking);
    fclose(stats);
    g_free(path);
}

void latc_aot_v2_report_coverage(bool before_exec)
{
    if (!getenv("LATX_AOT_V2_REPORT")) return;
    uint64_t image = atomic_load(&coverage_image_id);
    if (!image) {
        uint64_t now = g_get_monotonic_time();
        if (atomic_compare_exchange_strong(&coverage_image_id, &image, now)) {
            image = now;
        }
    }
    uint64_t sequence = atomic_fetch_add(&coverage_snapshot_sequence, 1) + 1;
    uint64_t lookups = aot_lookup_totals();
    /* Exec success never returns; a later snapshot supersedes a failed exec. */
    fprintf(stderr, "latx: AOT v2 coverage pid=%ld image=%" PRIu64
            " sequence=%" PRIu64 " event=%s hits=%" PRIu64
            " file_misses=%" PRIu64 " unattributed_file_misses=%" PRIu64
            " anonymous_misses=%" PRIu64 " unknown_misses=%" PRIu64
            " invalidation_protection=%" PRIu64 " invalidation_code_write=%" PRIu64
            " revalidation_changed_code=%" PRIu64 " miss_tracking=%d\n",
            (long)getpid(), image, sequence, before_exec ? "exec-attempt" : "exit",
            lookups,
            atomic_load(&file_dispatch_misses),
            atomic_load(&unattributed_file_dispatch_misses),
            atomic_load(&anonymous_dispatch_misses), atomic_load(&unknown_dispatch_misses),
            atomic_load(&invalidation_reasons[LATC_AOT_V2_INVALIDATE_PROTECTION]),
            atomic_load(&invalidation_reasons[LATC_AOT_V2_INVALIDATE_CODE_WRITE]),
            atomic_load(&revalidation_changed_code), dispatch_miss_tracking);
}

void latc_aot_v2_report_stats(void)
{
    static _Atomic bool reported;
    if (atomic_exchange(&reported, true)) {
        return;
    }
    latc_aot_runtime_flush_stats();
    submit_runtime_tbsets();
    write_stats_snapshot();
    if (!getenv("LATX_AOT_V2_REPORT")) return;
    if (key_bitmap_enabled) {
        fprintf(stderr, "latx: AOT v2 bitmap stats pid=%d new_keys=%llu\n", getpid(),
                (unsigned long long)atomic_load_explicit(&bitmap_commits, memory_order_relaxed));
    }
    latc_aot_v2_report_coverage(false);
    LatAotRegistryCountsV2 registry_counts = {0};
    if (registry_initialized) {
        pthread_mutex_lock(&elf_tracker_lock);
        recycle_retired_instances_locked();
        reclaim_host_module_snapshots();
        pthread_mutex_unlock(&elf_tracker_lock);
        lat_aot_v2_registry_counts(&registry, &registry_counts);
    }
    uint64_t lookups = aot_lookup_totals();
    fprintf(stderr,
            "latx: AOT v2 runtime stats direct_targets=%llu "
            "compat_tb_allocations=0 file_dispatch_misses=%llu "
            "nonfile_dispatch_misses=%llu compiler_submissions=%llu "
            "compiler_submission_failures=%llu "
            "compiler_submission_duplicates=%llu "
            "compiler_submission_throttled=%llu "
            "invalidated_instances=%llu invalidated_exec_ranges=%llu "
            "revalidated_instances=%llu revalidation_failures=%llu "
            "invalidation_unmap=%llu "
            "invalidation_map_fixed=%llu invalidation_protection=%llu "
            "invalidation_code_write=%llu signal_pc_lookups=%llu "
            "signal_pc_hits=%llu signal_pc_misses=%llu "
            "signal_invalidation_overlaps=%llu "
            "instance_live=%zu instance_retired=%zu instance_free=%zu "
            "instance_allocated=%zu registry_retired=%zu "
            "host_index_retired=%zu module_stats=%zu host_features=0x%llx "
            "miss_tracking=%d\n",
            (unsigned long long)lookups,
            (unsigned long long)atomic_load(&file_dispatch_misses),
            (unsigned long long)atomic_load(&nonfile_dispatch_misses),
            (unsigned long long)atomic_load(&compiler_submissions),
            (unsigned long long)atomic_load(&compiler_submission_failures),
            (unsigned long long)atomic_load(&compiler_submission_duplicates),
            (unsigned long long)atomic_load(&compiler_submission_throttled),
            (unsigned long long)atomic_load(&invalidated_instances),
            (unsigned long long)atomic_load(&invalidated_exec_ranges),
            (unsigned long long)atomic_load(&revalidated_instances),
            (unsigned long long)atomic_load(&revalidation_failures),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_UNMAP]),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_MAP_FIXED]),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_PROTECTION]),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_CODE_WRITE]),
            (unsigned long long)atomic_load(&signal_pc_lookups),
            (unsigned long long)atomic_load(&signal_pc_hits),
            (unsigned long long)atomic_load(&signal_pc_misses),
            (unsigned long long)atomic_load(&signal_invalidation_overlaps),
            atomic_load_explicit(&runtime_instance_live_count,
                                 memory_order_acquire),
            atomic_load_explicit(&runtime_instance_retired_count,
                                 memory_order_acquire),
            atomic_load_explicit(&runtime_instance_free_count,
                                 memory_order_acquire),
            atomic_load_explicit(&runtime_instance_allocated_count,
                                 memory_order_acquire),
            registry_counts.retired_snapshots,
            atomic_load_explicit(&host_modules_retired_count,
                                 memory_order_acquire),
            atomic_load_explicit(&module_stats_count,
                                 memory_order_acquire),
            (unsigned long long)available_aot_features(), dispatch_miss_tracking);
    if (atomic_load_explicit(&signal_last_generation,
                             memory_order_acquire)) {
        char source[65];
        uint64_t source_words[4];
        for (size_t i = 0; i < 4; i++) {
            source_words[i] = atomic_load_explicit(&signal_last_source[i],
                                                   memory_order_acquire);
        }
        digest_hex((const uint8_t *)source_words, source);
        fprintf(stderr,
                "latx: AOT v2 signal diagnostic source=%s generation=%llu "
                "guest_pc=0x%llx range=0x%llx-0x%llx\n",
                source,
                (unsigned long long)atomic_load(&signal_last_generation),
                (unsigned long long)atomic_load(&signal_last_guest_pc),
                (unsigned long long)atomic_load(&signal_last_guest_begin),
                (unsigned long long)atomic_load(&signal_last_guest_end));
    }
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        char source[65];
        digest_hex(stats->source_sha256, source);
        fprintf(stderr,
                "latx: AOT v2 module stats pid=%d source=%s "
                "range=0x%llx-0x%llx "
                "module=%s aot_lookups=%llu "
                "jit_fallbacks=%llu "
                "registration_ns=%llu miss_tracking=%d\n",
                getpid(), source,
                (unsigned long long)atomic_load(&stats->guest_begin),
                (unsigned long long)atomic_load(&stats->guest_end),
                module_state_name(atomic_load(&stats->state)),
                (unsigned long long)atomic_load_explicit(
                    &stats->aot_lookups, memory_order_relaxed),
                (unsigned long long)atomic_load(&stats->jit_fallbacks),
                (unsigned long long)atomic_load(&stats->registration_ns),
                dispatch_miss_tracking);
    }
}
