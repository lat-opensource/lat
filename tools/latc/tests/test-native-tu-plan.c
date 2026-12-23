#include "native-tu-plan.h"
#include "native-tu-audit.h"
#include "native-image.h"
#include "lat-aot-v2.h"
#include "lat-translation-config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char reuse_build_id[] =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

static size_t make_reuse_image(unsigned char *data, size_t capacity,
                               const LatTranslationConfig *config,
                               const uint64_t *rvas, const uint32_t *tb_tus,
                               size_t tb_count, const uint64_t *deps,
                               size_t tu_count)
{
    assert(tu_count > 0 && tu_count <= 3);
    memset(data, 0, capacity);
    LatNativeImageHeaderV2 *h = (void *)data;
    memcpy(h->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    h->version = LAT_NATIVE_IMAGE_VERSION;
    h->header_size = sizeof(*h);
    h->flags = LAT_NATIVE_IMAGE_PIE | LAT_NATIVE_IMAGE_NEEDS_FALLBACK |
               LAT_NATIVE_IMAGE_LBT | LAT_NATIVE_IMAGE_LSX |
               LAT_NATIVE_IMAGE_NO_PRECISE_SIGNAL_MAP |
               LAT_NATIVE_IMAGE_CONFIG_VERIFIED;
    strcpy(h->lat_build_id, reuse_build_id);
    memset(h->guest_sha256, 0x5a, sizeof(h->guest_sha256));
    h->guest_image_offset = sizeof(*h);
    h->guest_image_size = 8;
    h->preferred_guest_base = 0x400000;
    h->code_offset = (h->guest_image_offset + h->guest_image_size + 7) & ~UINT64_C(7);
    h->code_size = tu_count * 32;
    h->tb_table_offset = h->code_offset + h->code_size;
    h->tb_count = tb_count;
    h->relocation_offset = h->tb_table_offset +
                           tb_count * sizeof(LatNativeTbV1);
    h->relocation_count = 0;
    h->pc_map_offset = h->relocation_offset;
    h->pc_map_count = 0;
    h->tu_table_offset = h->pc_map_offset;
    h->tu_count = tu_count;

    LatNativeTuV1 *tus = (void *)(data + h->tu_table_offset);
    for (size_t i = 0; i < tu_count; i++) {
        tus[i] = (LatNativeTuV1){
            .code_offset = i * 32,
            .code_size = 32,
            .search_offset = i * 32 + 24,
            .config_dependencies = deps[i],
            .config_dependency_version = LAT_TRANSLATION_CONFIG_VERSION,
        };
    }
    unsigned next_slot[3] = {0, 0, 0};
    LatNativeTbV1 *tbs = (void *)(data + h->tb_table_offset);
    for (size_t i = 0; i < tb_count; i++) {
        assert(tb_tus[i] < tu_count && next_slot[tb_tus[i]] < 3);
        unsigned off = tb_tus[i] * 32 + next_slot[tb_tus[i]] * 8;
        next_slot[tb_tus[i]]++;
        tbs[i] = (LatNativeTbV1){
            .guest_pc = h->preferred_guest_base + rvas[i],
            .code_offset = off,
            .code_size = 8,
            .flags = 3,
            .tu_index = tb_tus[i],
        };
    }
    for (size_t i = 0; i < tu_count; i++) {
        for (unsigned slot = 0; slot < 3; slot++) {
            unsigned off = i * 32 + slot * 8;
            uint32_t nop = 0x03400000u, self = 0x50000000u;
            memcpy(data + h->code_offset + off, &nop, 4);
            memcpy(data + h->code_offset + off + 4, &self, 4);
        }
    }
    GBytes *encoded = NULL;
    char error[256] = {0};
    assert(!lat_translation_config_encode(config, &encoded, error, sizeof(error)));
    gsize length = 0;
    const void *bytes = g_bytes_get_data(encoded, &length);
    size_t size = h->tu_table_offset + tu_count * sizeof(LatNativeTuV1);
    assert(size + length <= capacity);
    memcpy(data + size, bytes, length);
    h->translation_config_size = length;
    h->translation_config_projection = 1;
    assert(!lat_translation_config_digest(config, h->translation_config_sha256,
                                          error, sizeof(error)));
    g_bytes_unref(encoded);
    return size + length;
}

static void test_reuse_merge(void)
{
    char error[256] = {0};
    LatTranslationConfig old, target;
    assert(!lat_translation_config_init(&old, reuse_build_id,
        LAT_CONFIG_ABI_X86_64, 1, error, sizeof(error)));
    old.compatibility_complete = true;
    old.values[LAT_CONFIG_PARALLEL] = 1;
    old.values[LAT_CONFIG_CVT_OPT] = 0;
    target = old;
    target.values[LAT_CONFIG_CVT_OPT] = 1;
    GBytes *old_encoded = NULL;
    assert(!lat_translation_config_encode(&old, &old_encoded, error, sizeof(error)));
    gsize old_config_size = 0;
    const void *old_config_bytes = g_bytes_get_data(old_encoded, &old_config_size);

    const uint64_t old_rvas[] = {0x10, 0x20};
    const uint32_t old_tus[] = {0, 1};
    const uint64_t old_deps[] = {0, UINT64_C(1) << LAT_CONFIG_CVT_OPT};
    unsigned char old_data[4096] = {0};
    size_t old_size = make_reuse_image(old_data, sizeof(old_data), &old,
        old_rvas, old_tus, 2, old_deps, 2);
    assert(!lat_native_image_validate(old_data, old_size, error, sizeof(error)));
    LatNativeTuExecutionAudit audit;
    assert(!lat_native_tu_audit_execution(old_data, old_size, &audit,
                                          error, sizeof(error)));

    LatTbKey required_keys[] = {
        {.guest_rva = 0x10, .flags = 3},
        {.guest_rva = 0x20, .flags = 3},
        {.guest_rva = 0x30, .flags = 3},
    };
    LatTbKeySet required = {.count = 3, .keys = required_keys};
    memcpy(required.source_sha256, ((LatNativeImageHeaderV2 *)old_data)->guest_sha256, 32);
    GBytes *encoded = NULL;
    assert(!lat_translation_config_encode(&target, &encoded, error, sizeof(error)));
    gsize target_size = 0;
    const void *target_bytes = g_bytes_get_data(encoded, &target_size);

    void *base = NULL;
    size_t base_size = 0;
    LatTbKeySet compile = {0};
    LatNativeTuReuseStats stats = {0};
    assert(!lat_native_tu_prepare_reuse_base(old_data, old_size,
        target_bytes, target_size, &required, &base, &base_size,
        &compile, &stats, error, sizeof(error)));
    assert(base && base_size && stats.retained_tus == 1 &&
           stats.affected_tus == 1 && stats.retained_keys == 1 &&
           stats.compile_keys == 2);
    assert(compile.count == 2 && compile.keys[0].guest_rva == 0x20 &&
           compile.keys[1].guest_rva == 0x30);
    const LatNativeImageHeaderV2 *base_header = base;
    assert(base_header->flags & LAT_NATIVE_IMAGE_CONFIG_VERIFIED);
    assert(!(base_header->flags & LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED));
    assert(base_header->tb_count == 1 && base_header->tu_count == 1);
    assert(!lat_native_image_validate(base, base_size, error, sizeof(error)));

    const uint64_t delta_rvas[] = {0x20, 0x30};
    const uint32_t delta_tus[] = {0, 0};
    const uint64_t delta_deps[] = {UINT64_C(1) << LAT_CONFIG_CVT_OPT};
    unsigned char delta_data[4096] = {0};
    size_t delta_size = make_reuse_image(delta_data, sizeof(delta_data),
        &target, delta_rvas, delta_tus, 2, delta_deps, 1);
    void *merged = NULL;
    size_t merged_size = 0;
    int merge_result = lat_native_tu_merge_reuse_delta(old_data, old_size,
        base, base_size, delta_data, delta_size, target_bytes, target_size,
        &required, &merged, &merged_size, &stats, error, sizeof(error));
    if (merge_result) fprintf(stderr, "reuse merge failed: %s\n", error);
    assert(!merge_result);
    assert(merged && merged_size);
    const LatNativeImageHeaderV2 *merged_header = merged;
    assert(merged_header->tb_count == 3 && merged_header->tu_count == 2);
    uint8_t target_digest[32];
    assert(!lat_translation_config_digest(&target, target_digest, error, sizeof(error)));
    assert(!memcmp(merged_header->translation_config_sha256, target_digest, 32));
    const LatNativeTbV1 *merged_tbs =
        (const void *)((const uint8_t *)merged + merged_header->tb_table_offset);
    assert(merged_tbs[0].guest_pc - merged_header->preferred_guest_base == 0x10);
    assert(merged_tbs[1].guest_pc - merged_header->preferred_guest_base == 0x20);
    assert(merged_tbs[2].guest_pc - merged_header->preferred_guest_base == 0x30);
    assert(!lat_native_image_validate(merged, merged_size, error, sizeof(error)));
    assert(!lat_native_tu_audit_execution(merged, merged_size, &audit,
                                          error, sizeof(error)));

    void *unused = NULL;
    size_t unused_size = 0;
    LatTbKeySet unused_keys = {0};
    assert(lat_native_tu_prepare_reuse_base(old_data, old_size,
        old_config_bytes, old_config_size, &required, &unused, &unused_size,
        &unused_keys, &stats, error, sizeof(error)));
    uint64_t all_deps[] = {
        UINT64_C(1) << LAT_CONFIG_CVT_OPT,
        UINT64_C(1) << LAT_CONFIG_CVT_OPT,
    };
    unsigned char all_data[4096] = {0};
    size_t all_size = make_reuse_image(all_data, sizeof(all_data), &old,
        old_rvas, old_tus, 2, all_deps, 2);
    assert(lat_native_tu_prepare_reuse_base(all_data, all_size,
        target_bytes, target_size, &required, &unused, &unused_size,
        &unused_keys, &stats, error, sizeof(error)) == 1);
    LatTranslationConfig incomplete = old;
    incomplete.compatibility_complete = false;
    GBytes *bad_bytes = NULL;
    assert(!lat_translation_config_encode(&incomplete, &bad_bytes, error, sizeof(error)));
    gsize bad_size = 0;
    const void *bad = g_bytes_get_data(bad_bytes, &bad_size);
    assert(lat_native_tu_prepare_reuse_base(old_data, old_size,
        bad, bad_size, &required, &unused, &unused_size,
        &unused_keys, &stats, error, sizeof(error)));
    g_bytes_unref(bad_bytes);

    const uint64_t partial_rvas[] = {0x20};
    const uint32_t partial_tus[] = {0};
    unsigned char partial_delta[4096] = {0};
    size_t partial_size = make_reuse_image(partial_delta, sizeof(partial_delta),
        &target, partial_rvas, partial_tus, 1, delta_deps, 1);
    assert(lat_native_tu_merge_reuse_delta(old_data, old_size,
        base, base_size, partial_delta, partial_size, target_bytes, target_size,
        &required, &merged, &merged_size, &stats, error, sizeof(error)));

    free(merged);
    free(base);
    lat_tb_key_set_destroy(&compile);
    g_bytes_unref(old_encoded);
    g_bytes_unref(encoded);
    puts("test-native-tu-plan: PASS verified-reuse/merge/fallback/reject");
}

static void test_config_plan(const unsigned char *original, size_t size)
{
    unsigned char data[8192] = {0};
    memcpy(data, original, size);
    LatNativeImageHeaderV2 *h = (void *)data;
    memset(h->lat_build_id, '0', 64);
    h->lat_build_id[64] = 0;
    h->flags |= LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED;
    h->translation_config_projection = 1;
    LatTranslationConfig old, target;
    char error[256] = {0};
    assert(!lat_translation_config_init(&old, h->lat_build_id,
        LAT_CONFIG_ABI_X86_64, 1, error, sizeof(error)));
    old.native_replay_domain = true;
    old.values[LAT_CONFIG_PARALLEL] = 1;
    GBytes *encoded = NULL;
    assert(!lat_translation_config_encode(&old, &encoded, error, sizeof(error)));
    gsize length;
    const void *bytes = g_bytes_get_data(encoded, &length);
    assert(length <= sizeof(data) - size);
    memcpy(data + size, bytes, length);
    h->translation_config_size = length;
    assert(!lat_translation_config_digest(&old, h->translation_config_sha256,
                                          error, sizeof(error)));
    LatNativeTuV1 *tus = (void *)(data + h->tu_table_offset);
    for (unsigned i = 0; i < h->tu_count; i++) {
        tus[i].config_dependency_version = LAT_TRANSLATION_CONFIG_VERSION;
        tus[i].config_dependencies = UINT64_C(1) << LAT_CONFIG_ROUNDING_OPT;
    }
    /* Only alias TU1 reads CVT; it must select TU0 and incoming owners too. */
    tus[1].config_dependencies |= UINT64_C(1) << LAT_CONFIG_CVT_OPT;
    LatTbKeySet plan = {0};
    uint64_t changed;
    assert(!lat_native_tu_config_plan(data, size + length, bytes, length,
        &plan, &changed, error, sizeof(error)));
    assert(!changed && !plan.count);
    lat_tb_key_set_destroy(&plan);
    g_bytes_unref(encoded);
    target = old;
    target.values[LAT_CONFIG_CVT_OPT] = 1;
    assert(!lat_translation_config_encode(&target, &encoded, error, sizeof(error)));
    bytes = g_bytes_get_data(encoded, &length);
    assert(!lat_native_tu_config_plan(data, size + h->translation_config_size,
        bytes, length, &plan, &changed, error, sizeof(error)));
    assert(changed == (UINT64_C(1) << LAT_CONFIG_CVT_OPT) && plan.count == 5);
    const unsigned expected[] = {0x10, 0x20, 0x28, 0x30, 0x40};
    for (unsigned i = 0; i < 5; i++) assert(plan.keys[i].guest_rva == expected[i]);
    lat_tb_key_set_destroy(&plan);

    LatTbKey runtime_key = {.guest_rva = 0x60, .flags = 3};
    LatTbKey static_keys[] = {
        {.guest_rva = 0x50, .flags = 3},
        {.guest_rva = 0x60, .flags = 3},
        {.guest_rva = 0x70, .flags = 3},
    };
    LatTbKeySet runtime = {.count = 1, .keys = &runtime_key};
    LatTbKeySet static_candidates = {.count = 3, .keys = static_keys};
    memcpy(runtime.source_sha256, h->guest_sha256, 32);
    memcpy(static_candidates.source_sha256, h->guest_sha256, 32);
    LatNativeTuMigrationPlan migration = {0};
    assert(!lat_native_tu_migration_plan(data, size + h->translation_config_size,
        bytes, length, &runtime, &static_candidates, &migration,
        error, sizeof(error)));
    assert(migration.kind == LAT_NATIVE_TU_MIGRATION_PARTIAL);
    assert(migration.changed_fields == (UINT64_C(1) << LAT_CONFIG_CVT_OPT));
    assert(migration.affected_keys.count == 5);
    assert(migration.retained_keys.count == 1 &&
           migration.retained_keys.keys[0].guest_rva == 0x50);
    assert(migration.compile_required_keys.count == 6);
    const unsigned required_expected[] =
        {0x10, 0x20, 0x28, 0x30, 0x40, 0x60};
    for (unsigned i = 0; i < 6; i++) {
        assert(migration.compile_required_keys.keys[i].guest_rva ==
               required_expected[i]);
    }
    assert(migration.deferred_static_keys.count == 1 &&
           migration.deferred_static_keys.keys[0].guest_rva == 0x70);
    assert(!migration.configuration_contract_complete);
    assert(!migration.reuse_authorized && !migration.movement_certified);

    unsigned char delta_data[8192] = {0};
    memcpy(delta_data, data, size);
    LatNativeImageHeaderV2 *delta_header = (void *)delta_data;
    memcpy(delta_data + size, bytes, length);
    delta_header->translation_config_size = length;
    memcpy(delta_header->translation_config_sha256,
           migration.target_config_sha256, 32);
    LatNativeTuMigrationBinding binding = {0};
    assert(!lat_native_tu_migration_bind_delta(data,
        size + h->translation_config_size, delta_data, size + length,
        &migration, &binding, error, sizeof(error)));
    assert(binding.status == LAT_NATIVE_TU_MIGRATION_BIND_EXPAND_AND_RECOMPILE);
    assert(binding.collision_keys.count == 1 &&
           binding.collision_keys.keys[0].guest_rva == 0x50);
    assert(binding.missing_required_keys.count == 1 &&
           binding.missing_required_keys.keys[0].guest_rva == 0x60);
    assert(!binding.covers_required_keys);
    lat_native_tu_migration_binding_destroy(&binding);
    delta_header->lat_build_id[0] ^= 1;
    assert(lat_native_tu_migration_bind_delta(data,
        size + h->translation_config_size, delta_data, size + length,
        &migration, &binding, error, sizeof(error)));
    delta_header->lat_build_id[0] ^= 1;
    lat_native_tu_migration_plan_destroy(&migration);

    LatNativeTuMigrationPlan partial_plan = {0};
    assert(!lat_native_tu_migration_plan(
        data, size + h->translation_config_size, bytes, length,
        NULL, NULL, &partial_plan, error, sizeof(error)));
    assert(partial_plan.kind == LAT_NATIVE_TU_MIGRATION_PARTIAL);
    void *partial_delta = NULL;
    size_t partial_delta_size = 0;
    int extract_result = lat_native_tu_extract(
        data, size + h->translation_config_size,
        &partial_plan.retained_keys, &partial_delta, &partial_delta_size,
        error, sizeof(error));
    if (extract_result) fprintf(stderr, "extract failed: %s\n", error);
    assert(!extract_result);
    assert(partial_delta_size >= h->translation_config_size);
    LatNativeImageHeaderV2 *partial_header = partial_delta;
    assert(partial_header->translation_config_size == length);
    memcpy((uint8_t *)partial_delta + partial_delta_size - length, bytes, length);
    partial_header->translation_config_size = length;
    memcpy(partial_header->translation_config_sha256,
           partial_plan.target_config_sha256, 32);
    assert(!lat_native_tu_migration_bind_delta(
        data, size + h->translation_config_size,
        partial_delta, partial_delta_size, &partial_plan, &binding,
        error, sizeof(error)));
    assert(binding.status == LAT_NATIVE_TU_MIGRATION_BIND_READY);
    LatNativeTuMigrationCandidate candidate = {0};
    assert(!lat_native_tu_migration_prepare_candidate(
        data, size + h->translation_config_size,
        partial_delta, partial_delta_size, &partial_plan, &binding,
        &candidate, error, sizeof(error)));
    assert(candidate.retained_native && candidate.retained_native_size);
    assert(candidate.replacement_native && candidate.replacement_native_size);
    assert(candidate.retained_keys.count == 1 &&
           candidate.retained_keys.keys[0].guest_rva == 0x50);
    assert(candidate.replacement_keys.count == 5 &&
           !lat_tb_key_set_contains(&candidate.replacement_keys, 0x50, 3));
    lat_native_tu_migration_candidate_destroy(&candidate);
    unsigned char mutated_old[8192];
    memcpy(mutated_old, data, size + h->translation_config_size);
    mutated_old[h->code_offset] ^= 1;
    assert(lat_native_tu_migration_bind_delta(
        mutated_old, size + h->translation_config_size,
        partial_delta, partial_delta_size, &partial_plan, &binding,
        error, sizeof(error)));
    lat_native_tu_migration_binding_destroy(&binding);
    g_free(partial_delta);
    lat_native_tu_migration_plan_destroy(&partial_plan);

    runtime.source_sha256[0] ^= 1;
    assert(lat_native_tu_migration_plan(data, size + h->translation_config_size,
        bytes, length, &runtime, &static_candidates, &migration,
        error, sizeof(error)));
    runtime.source_sha256[0] ^= 1;

    GBytes *same = NULL;
    assert(!lat_translation_config_encode(&old, &same, error, sizeof(error)));
    gsize same_length;
    const void *same_bytes = g_bytes_get_data(same, &same_length);
    assert(!lat_native_tu_migration_plan(
        data, size + h->translation_config_size, same_bytes, same_length,
        NULL, NULL, &migration, error, sizeof(error)));
    assert(migration.kind == LAT_NATIVE_TU_MIGRATION_NOOP);
    assert(!migration.changed_fields);
    assert(migration.affected_keys.count == 0 &&
           migration.retained_keys.count == 6);
    lat_native_tu_migration_plan_destroy(&migration);
    g_bytes_unref(same);

    static_candidates.source_sha256[0] ^= 1;
    assert(lat_native_tu_migration_plan(data, size + h->translation_config_size,
        bytes, length, &runtime, &static_candidates, &migration,
        error, sizeof(error)));
    static_candidates.source_sha256[0] ^= 1;

    unsigned char all_data[8192];
    memcpy(all_data, data, size + h->translation_config_size);
    LatNativeTuV1 *all_tus = (void *)(all_data + h->tu_table_offset);
    for (unsigned i = 0; i < h->tu_count; i++) {
        all_tus[i].config_dependencies |= UINT64_C(1) << LAT_CONFIG_CVT_OPT;
    }
    assert(!lat_native_tu_migration_plan(
        all_data, size + h->translation_config_size, bytes, length,
        &runtime, NULL, &migration, error, sizeof(error)));
    assert(migration.kind == LAT_NATIVE_TU_MIGRATION_FULL);
    assert(migration.affected_keys.count == 6 && !migration.retained_keys.count);

    unsigned char full_delta[8192] = {0};
    memcpy(full_delta, all_data, size);
    LatNativeImageHeaderV2 *full_delta_header = (void *)full_delta;
    memcpy(full_delta + size, bytes, length);
    full_delta_header->translation_config_size = length;
    memcpy(full_delta_header->translation_config_sha256,
           migration.target_config_sha256, 32);
    assert(!lat_native_tu_migration_bind_delta(
        all_data, size + h->translation_config_size,
        full_delta, size + length, &migration, &binding,
        error, sizeof(error)));
    assert(binding.status == LAT_NATIVE_TU_MIGRATION_BIND_REJECT);
    assert(!binding.collision_keys.count &&
           binding.missing_required_keys.count == 1 &&
           binding.missing_required_keys.keys[0].guest_rva == 0x60);
    lat_native_tu_migration_binding_destroy(&binding);
    lat_native_tu_migration_plan_destroy(&migration);

    assert(!lat_native_tu_migration_plan(
        all_data, size + h->translation_config_size, bytes, length,
        NULL, NULL, &migration, error, sizeof(error)));
    assert(migration.kind == LAT_NATIVE_TU_MIGRATION_FULL);
    assert(!lat_native_tu_migration_bind_delta(
        all_data, size + h->translation_config_size,
        full_delta, size + length, &migration, &binding,
        error, sizeof(error)));
    assert(binding.status == LAT_NATIVE_TU_MIGRATION_BIND_READY);
    assert(!binding.collision_keys.count && !binding.missing_required_keys.count);
    assert(!lat_native_tu_migration_prepare_candidate(
        all_data, size + h->translation_config_size,
        full_delta, size + length, &migration, &binding,
        &candidate, error, sizeof(error)));
    assert(!candidate.retained_native && !candidate.retained_native_size);
    assert(candidate.replacement_native && candidate.replacement_native_size);
    assert(!candidate.retained_keys.count &&
           candidate.replacement_keys.count == 6);
    lat_native_tu_migration_candidate_destroy(&candidate);
    lat_native_tu_migration_binding_destroy(&binding);
    lat_native_tu_migration_plan_destroy(&migration);
    if (LAT_AOT_V2_TBSET_RECORD_LIMIT >= 6) {
        tus[4].config_dependency_version = 0;
        tus[4].config_dependencies = 0;
        assert(!lat_native_tu_config_plan(data, size + h->translation_config_size,
            bytes, length, &plan, &changed, error, sizeof(error)));
        assert(plan.count == 6);
        lat_tb_key_set_destroy(&plan);
        /* Unknown metadata does not turn an identical snapshot into a change. */
        GBytes *same = NULL;
        assert(!lat_translation_config_encode(&old, &same, error, sizeof(error)));
        gsize same_length;
        const void *same_bytes = g_bytes_get_data(same, &same_length);
        assert(!lat_native_tu_config_plan(data, size + h->translation_config_size,
            same_bytes, same_length, &plan, &changed, error, sizeof(error)));
        assert(!changed && !plan.count);
        lat_tb_key_set_destroy(&plan);
        g_bytes_unref(same);
    }
    assert(lat_native_tu_config_plan(data, size + h->translation_config_size,
        bytes, length - 1, &plan, &changed, error, sizeof(error)));
    g_bytes_unref(encoded);
    target = old;
    target.features[0] = 1;
    assert(!lat_translation_config_encode(&target, &encoded, error, sizeof(error)));
    bytes = g_bytes_get_data(encoded, &length);
    assert(!lat_native_tu_config_plan(data, size + h->translation_config_size,
        bytes, length, &plan, &changed, error, sizeof(error)));
    assert(changed == LAT_CONFIG_CPU_FEATURES_BIT);
    if (LAT_AOT_V2_TBSET_RECORD_LIMIT >= 6) {
        assert(plan.count == 1 && plan.keys[0].guest_rva == 0x50);
    } else {
        assert(!plan.count);
    }
    lat_tb_key_set_destroy(&plan);
    g_bytes_unref(encoded);
    target = old;
    target.native_replay_domain = false;
    assert(!lat_translation_config_encode(&target, &encoded, error, sizeof(error)));
    bytes = g_bytes_get_data(encoded, &length);
    assert(lat_native_tu_config_plan(data, size + h->translation_config_size,
        bytes, length, &plan, &changed, error, sizeof(error)));
    g_bytes_unref(encoded);
    target = old;
    target.build_id[0] ^= 1;
    assert(!lat_translation_config_encode(&target, &encoded, error, sizeof(error)));
    bytes = g_bytes_get_data(encoded, &length);
    assert(lat_native_tu_config_plan(data, size + h->translation_config_size,
        bytes, length, &plan, &changed, error, sizeof(error)));
    g_bytes_unref(encoded);
    for (int domain = 0; domain < 3; domain++) {
        target = old;
        if (domain == 0) target.guest_abi = LAT_CONFIG_ABI_I386;
        if (domain == 1) target.feature_count++;
        if (domain == 2) target.compatibility_complete = true;
        assert(!lat_translation_config_encode(&target, &encoded, error, sizeof(error)));
        bytes = g_bytes_get_data(encoded, &length);
        assert(lat_native_tu_config_plan(data, size + h->translation_config_size,
            bytes, length, &plan, &changed, error, sizeof(error)));
        g_bytes_unref(encoded);
    }
    assert(lat_native_tu_config_plan(original, size, NULL, 0, &plan, &changed,
                                     error, sizeof(error)));
}

int main(void)
{
    unsigned char data[4096] = {0};
    LatNativeImageHeaderV2 *h = (void *)data;
    memcpy(h->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    h->version = LAT_NATIVE_IMAGE_VERSION;
    h->header_size = sizeof(*h);
    h->flags = LAT_NATIVE_IMAGE_NO_PRECISE_SIGNAL_MAP;
    strcpy(h->lat_build_id, "test-build");
    h->guest_image_offset = sizeof(*h);
    h->guest_image_size = 8;
    h->preferred_guest_base = 0x400000;
    h->code_offset = h->guest_image_offset + h->guest_image_size;
    h->code_size = 5 * 32;
    h->tb_table_offset = h->code_offset + h->code_size;
    h->tb_count = 7;
    h->relocation_offset = h->tb_table_offset + h->tb_count * sizeof(LatNativeTbV1);
    h->relocation_count = 2;
    h->pc_map_offset = h->relocation_offset + 2 * sizeof(LatNativeRelocationV1);
    h->tu_table_offset = h->pc_map_offset;
    h->tu_count = 5;
    size_t size = h->tu_table_offset + h->tu_count * sizeof(LatNativeTuV1);
    LatNativeTbV1 *tbs = (void *)(data + h->tb_table_offset);
    LatNativeTuV1 *tus = (void *)(data + h->tu_table_offset);
    LatNativeRelocationV1 *rel = (void *)(data + h->relocation_offset);
    for (unsigned int i = 0; i < 5; i++) {
        tus[i] = (LatNativeTuV1){.code_offset = i * 32, .code_size = 32,
                                .search_offset = i * 32 + 24};
    }
    /* TU0 shares two keys; TU1 aliases the second. TU2 -> TU3 -> TU0.
     * TU4 is unrelated and must remain reusable. */
    const unsigned int owners[] = {0, 0, 1, 1, 2, 3, 4};
    const unsigned int pcs[] = {0x10, 0x20, 0x20, 0x28, 0x30, 0x40, 0x50};
    for (unsigned int i = 0; i < 7; i++) {
        tbs[i] = (LatNativeTbV1){.guest_pc = h->preferred_guest_base + pcs[i],
            .code_offset = owners[i] * 32 + (i == 1 || i == 3 ? 8 : 0),
            .code_size = 8, .flags = 3, .tu_index = owners[i]};
    }
    for (unsigned int i = 0; i < h->code_size / 4; i++) {
        uint32_t nop = 0x03400000u;
        memcpy(data + h->code_offset + i * 4, &nop, sizeof(nop));
    }
    uint32_t branch = 0x50000000u;
    for (unsigned int i = 0; i < h->tb_count; i++) {
        memcpy(data + h->code_offset + tbs[i].code_offset + 4, &branch, 4);
    }
    memcpy(data + h->code_offset + 64, &branch, sizeof(branch));
    memcpy(data + h->code_offset + 96, &branch, sizeof(branch));
    rel[0] = (LatNativeRelocationV1){.code_offset = 64,
        .kind = LAT_NATIVE_RELOC_TB_TARGET, .slots = 1,
        .physical_target_plus_one = 6};
    rel[1] = (LatNativeRelocationV1){.code_offset = 96,
        .kind = LAT_NATIVE_RELOC_TB_TARGET, .slots = 1,
        .physical_target_plus_one = 1};
    LatTbKey key = {.guest_rva = 0x10, .flags = 3};
    LatTbKeySet seeds = {.count = 1, .keys = &key, .sequence = 42}, plan = {0};
    char error[256] = {0};
    assert(!lat_native_image_validate(data, size, error, sizeof(error)));
    test_config_plan(data, size);
    test_reuse_merge();
    assert(!lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    assert(plan.count == 5 && plan.sequence == 42);
    const unsigned int expected[] = {0x10, 0x20, 0x28, 0x30, 0x40};
    for (unsigned int i = 0; i < 5; i++) assert(plan.keys[i].guest_rva == expected[i]);
    lat_tb_key_set_destroy(&plan);
    /* Reverse direction must not pull unchanged outgoing dependencies in. */
    key.guest_rva = 0x30;
    assert(!lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    assert(plan.count == 1 && plan.keys[0].guest_rva == 0x30);
    lat_tb_key_set_destroy(&plan);
    /* Cycle termination: TU0 -> TU3 -> TU0, with TU1 aliasing TU0. */
    rel[0].code_offset = 0;
    rel[0].physical_target_plus_one = 6;
    rel[1].physical_target_plus_one = 1;
    key.guest_rva = 0x10;
    assert(!lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    assert(plan.count == 4 && plan.keys[2].guest_rva == 0x28 &&
           plan.keys[3].guest_rva == 0x40);
    lat_tb_key_set_destroy(&plan);
    seeds.count = 0;
    assert(!lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    assert(!plan.count && plan.sequence == 42);
    lat_tb_key_set_destroy(&plan);
    seeds.count = 1;
    key.guest_rva = 0x99;
    assert(lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    key.guest_rva = 0x10;
    /* An incoming edge to only the alias TU must propagate to its owner. */
    rel[0].code_offset = 64;
    rel[0].physical_target_plus_one = 3;
    rel[1].physical_target_plus_one = 1;
    assert(!lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    assert(plan.count == 5);
    lat_tb_key_set_destroy(&plan);
    seeds.source_sha256[0] = 1;
    assert(lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    seeds.source_sha256[0] = 0;
    rel[0].code_offset = 63;
    assert(lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    rel[0].code_offset = 64;
    rel[0].physical_target_plus_one = 8;
    assert(lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    rel[0].physical_target_plus_one = 3;
    key.flags = 1;
    assert(lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error)));
    key.flags = 3;
    assert(lat_native_tu_plan(data, size - 1, &seeds, &plan, error, sizeof(error)));
    LatTbKey two_keys[] = {{.guest_rva = 0x10, .flags = 3},
                          {.guest_rva = 0x30, .flags = 3}};
    seeds.keys = two_keys;
    seeds.count = 2;
    rel[0].code_offset = 128;
    rel[0].physical_target_plus_one = 1;
    rel[1].physical_target_plus_one = 5;
    int status = lat_native_tu_plan(data, size, &seeds, &plan, error, sizeof(error));
    if (LAT_AOT_V2_TBSET_RECORD_LIMIT >= 6) {
        assert(!status && plan.count == 6);
        lat_tb_key_set_destroy(&plan);
    } else {
        assert(status && strstr(error, "exceeds TB set record limit"));
        assert(!plan.keys && !plan.count);
    }
    puts("test-native-tu-plan: PASS unique-key-limit/physical-alias");
    puts("test-native-tu-plan: PASS shared/alias/incoming/cycle/empty/reject");
    return 0;
}
