#include "lat-file-digest.h"
#include "native-tu-plan.h"
#include "native-image.h"
#include "native-tu-audit.h"
#include "lat-aot-v2.h"
#include "lat-translation-config.h"
#include "config-host.h"

#include <glib.h>
#include <limits.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int fail(char *error, size_t size, const char *format, ...)
{
    if (error && size) {
        va_list args;
        va_start(args, format);
        vsnprintf(error, size, format, args);
        va_end(args);
    }
    return -1;
}

static uint32_t root(uint32_t *parents, uint32_t node)
{
    while (parents[node] != node) {
        parents[node] = parents[parents[node]];
        node = parents[node];
    }
    return node;
}

static int patch_owner(const LatNativeTuV1 *tus, uint64_t count,
                        const LatNativeRelocationV1 *patch)
{
    uint64_t left = 0, right = count;
    while (left < right) {
        uint64_t middle = left + (right - left) / 2;
        if (tus[middle].code_offset <= patch->code_offset) left = middle + 1;
        else right = middle;
    }
    if (!left) return -1;
    const LatNativeTuV1 *tu = &tus[left - 1];
    uint64_t offset = patch->code_offset - tu->code_offset;
    if (offset >= tu->code_size || patch->slots * 4 > tu->code_size - offset) {
        return -1;
    }
    return (int)(left - 1);
}

static int select_tus(const LatNativeImageHeaderV2 *h,
    const LatNativeTbV1 *tbs, const LatNativeTuV1 *tus,
    const LatNativeRelocationV1 *rel, const LatTbKeySet *seeds,
    uint64_t changed, uint32_t **parents_out, bool **selected_out,
    char *error, size_t error_size)
{
    *parents_out = NULL;
    *selected_out = NULL;
    g_autofree uint32_t *parents = g_new(uint32_t, h->tu_count);
    g_autofree bool *selected = g_new0(bool, h->tu_count);
    g_autoptr(GPtrArray) incoming = g_ptr_array_new_with_free_func(
        (GDestroyNotify)g_array_unref);
    g_autoptr(GArray) queue = g_array_new(FALSE, FALSE, sizeof(uint32_t));
    for (uint32_t i = 0; i < h->tu_count; i++) {
        parents[i] = i;
        g_ptr_array_add(incoming, g_array_new(FALSE, FALSE, sizeof(uint32_t)));
    }
    for (uint64_t i = 0; i < h->tb_count; i++) {
        if (tbs[i].flags != 3 || tbs[i].guest_pc < h->preferred_guest_base) {
            return fail(error, error_size,
                        "native TU plan requires RVA-compatible parallel keys");
        }
        if (i && tbs[i].guest_pc == tbs[i - 1].guest_pc &&
            tbs[i].flags == tbs[i - 1].flags) {
            uint32_t a = root(parents, tbs[i - 1].tu_index);
            uint32_t b = root(parents, tbs[i].tu_index);
            parents[b] = a;
        }
    }
    for (uint64_t i = 0; i < h->relocation_count; i++) {
        int owner = patch_owner(tus, h->tu_count, &rel[i]);
        if (owner < 0) {
            return fail(error, error_size,
                        "native TU plan relocation has no complete TU owner");
        }
        if (rel[i].physical_target_plus_one) {
            if (rel[i].physical_target_plus_one > h->tb_count) {
                return fail(error, error_size,
                            "native TU plan has an invalid physical target");
            }
            uint32_t target = root(parents,
                tbs[rel[i].physical_target_plus_one - 1].tu_index);
            uint32_t source = root(parents, owner);
            GArray *edges = g_ptr_array_index(incoming, target);
            g_array_append_val(edges, source);
        }
    }
    for (size_t i = 0; seeds && i < seeds->count; i++) {
        const LatTbKey *key = &seeds->keys[i];
        if (key->flags != 3 || key->reserved ||
            key->guest_rva > UINT64_MAX - h->preferred_guest_base) {
            return fail(error, error_size, "invalid TU plan seed key");
        }
        uint64_t pc = key->guest_rva + h->preferred_guest_base;
        uint64_t left = 0, right = h->tb_count;
        while (left < right) {
            uint64_t middle = left + (right - left) / 2;
            if (tbs[middle].guest_pc < pc) left = middle + 1;
            else right = middle;
        }
        if (left == h->tb_count || tbs[left].guest_pc != pc) {
            return fail(error, error_size,
                        "TU plan seed is absent from native image");
        }
        uint32_t node = root(parents, tbs[left].tu_index);
        if (!selected[node]) {
            selected[node] = true;
            g_array_append_val(queue, node);
        }
    }
    for (uint32_t i = 0; changed && i < h->tu_count; i++) {
        if (!tus[i].config_dependency_version ||
            (tus[i].config_dependencies & changed)) {
            uint32_t node = root(parents, i);
            if (!selected[node]) {
                selected[node] = true;
                g_array_append_val(queue, node);
            }
        }
    }
    for (guint i = 0; i < queue->len; i++) {
        GArray *edges = g_ptr_array_index(incoming,
                                          g_array_index(queue, uint32_t, i));
        for (guint j = 0; j < edges->len; j++) {
            uint32_t node = g_array_index(edges, uint32_t, j);
            if (!selected[node]) {
                selected[node] = true;
                g_array_append_val(queue, node);
            }
        }
    }
    *parents_out = g_steal_pointer(&parents);
    *selected_out = g_steal_pointer(&selected);
    return 0;
}

static int plan_tus(const void *data, size_t size, const LatTbKeySet *seeds,
    uint64_t changed, LatTbKeySet *result, char *error, size_t error_size)
{
    if (!result) return fail(error, error_size, "missing TU plan output");
    memset(result, 0, sizeof(*result));
    if (!seeds || (seeds->count && !seeds->keys) ||
        lat_native_image_validate(data, size, error, error_size)) return -1;
    const LatNativeImageHeaderV2 *h = data;
    if (!h->tu_count || h->tu_count > INT_MAX || h->tb_count > UINT32_MAX ||
        memcmp(h->guest_sha256, seeds->source_sha256, 32)) {
        return fail(error, error_size, "native TU plan source or TU metadata mismatch");
    }
    const uint8_t *bytes = data;
    const LatNativeTbV1 *tbs = (const void *)(bytes + h->tb_table_offset);
    const LatNativeTuV1 *tus = (const void *)(bytes + h->tu_table_offset);
    const LatNativeRelocationV1 *rel = (const void *)(bytes + h->relocation_offset);
    g_autofree uint32_t *parents = NULL;
    g_autofree bool *selected = NULL;
    if (select_tus(h, tbs, tus, rel, seeds, changed, &parents, &selected,
                   error, error_size)) return -1;
    g_autoptr(GArray) keys = g_array_new(FALSE, FALSE, sizeof(LatTbKey));
    for (uint64_t i = 0; i < h->tb_count; i++) {
        if (selected[root(parents, tbs[i].tu_index)]) {
            LatTbKey key = {.guest_rva = tbs[i].guest_pc - h->preferred_guest_base,
                            .flags = tbs[i].flags};
            if (keys->len) {
                const LatTbKey *previous = &g_array_index(keys, LatTbKey,
                                                          keys->len - 1);
                if (previous->guest_rva == key.guest_rva &&
                    previous->flags == key.flags) continue;
            }
            if (keys->len == LAT_AOT_V2_TBSET_RECORD_LIMIT) {
                return fail(error, error_size, "TU plan exceeds TB set record limit");
            }
            g_array_append_val(keys, key);
        }
    }
    memcpy(result->source_sha256, seeds->source_sha256, 32);
    result->sequence = seeds->sequence;
    result->count = keys->len;
    result->keys = (LatTbKey *)g_array_free(g_steal_pointer(&keys), FALSE);
    if (lat_tb_key_set_sort_unique(result, error, error_size)) {
        lat_tb_key_set_destroy(result);
        return -1;
    }
    return 0;
}

int lat_native_tu_plan(const void *data, size_t size, const LatTbKeySet *seeds,
                       LatTbKeySet *result, char *error, size_t error_size)
{
    return plan_tus(data, size, seeds, 0, result, error, error_size);
}

int lat_native_tu_config_plan(const void *data, size_t size,
    const void *target, size_t target_size, LatTbKeySet *result,
    uint64_t *changed, char *error, size_t error_size)
{
    if (!result || !changed) {
        return fail(error, error_size, "missing configuration TU plan output");
    }
    memset(result, 0, sizeof(*result));
    *changed = LAT_CONFIG_ALL_BITS;
    if (lat_native_image_validate(data, size, error, error_size)) return -1;
    const LatNativeImageHeaderV2 *h = data;
    if (!(h->flags & (LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED |
                      LAT_NATIVE_IMAGE_CONFIG_VERIFIED))) {
        return fail(error, error_size, "native TU plan requires a configuration snapshot");
    }
    LatTranslationConfig old_config, target_config;
    if (lat_translation_config_decode((const uint8_t *)data + size -
            h->translation_config_size, h->translation_config_size, NULL,
            &old_config, error, error_size) ||
        lat_translation_config_decode(target, target_size, old_config.build_id,
            &target_config, error, error_size) ||
        lat_translation_config_diff(&old_config, &target_config, changed,
            error, error_size)) return -1;
    LatTbKeySet seeds = {0};
    memcpy(seeds.source_sha256, h->guest_sha256, 32);
    return plan_tus(data, size, &seeds, *changed, result, error, error_size);
}

static int native_key_set(const LatNativeImageHeaderV2 *header,
                          const LatNativeTbV1 *tbs, LatTbKeySet *set,
                          char *error, size_t error_size)
{
    if (header->tb_count > LAT_AOT_V2_TBSET_RECORD_LIMIT) {
        return fail(error, error_size, "native key set exceeds record limit");
    }
    memset(set, 0, sizeof(*set));
    memcpy(set->source_sha256, header->guest_sha256, 32);
    set->keys = header->tb_count ?
        malloc(header->tb_count * sizeof(LatTbKey)) : NULL;
    if (header->tb_count && !set->keys) {
        return fail(error, error_size, "out of memory building native key set");
    }
    for (uint64_t i = 0; i < header->tb_count; i++) {
        set->keys[set->count++] = (LatTbKey) {
            .guest_rva = tbs[i].guest_pc - header->preferred_guest_base,
            .flags = tbs[i].flags,
        };
    }
    if (lat_tb_key_set_sort_unique(set, error, error_size)) {
        lat_tb_key_set_destroy(set);
        return -1;
    }
    return 0;
}

static int normalized_key_set(const LatTbKeySet *input,
                              const uint8_t source_sha256[32],
                              LatTbKeySet *result,
                              char *error, size_t error_size)
{
    LatTbKeySet empty = {0};
    if (input && (input->count > LAT_AOT_V2_TBSET_RECORD_LIMIT ||
                  (input->count && !input->keys))) {
        return fail(error, error_size, "invalid migration plan key set");
    }
    for (size_t i = 0; input && i < input->count; i++) {
        if (input->keys[i].flags != 3 || input->keys[i].reserved) {
            return fail(error, error_size,
                        "migration plan requires RVA-compatible parallel keys");
        }
    }
    memcpy(empty.source_sha256, source_sha256, 32);
    return lat_tb_key_set_union(input ? input : &empty, &empty, result,
                                error, error_size);
}

static void hash_bytes_sha256(const void *data, size_t size,
                              uint8_t digest[32])
{
    LatFileDigest *checksum = lat_file_digest_new();
    lat_file_digest_update(checksum, data, size);
    gsize digest_size = 32;
    lat_file_digest_get(checksum, digest, &digest_size);
    lat_file_digest_free(checksum);
}

void lat_native_tu_migration_plan_destroy(LatNativeTuMigrationPlan *plan)
{
    if (!plan) return;
    lat_tb_key_set_destroy(&plan->affected_keys);
    lat_tb_key_set_destroy(&plan->retained_keys);
    lat_tb_key_set_destroy(&plan->compile_required_keys);
    lat_tb_key_set_destroy(&plan->deferred_static_keys);
    memset(plan, 0, sizeof(*plan));
}

int lat_native_tu_migration_plan(const void *data, size_t size,
    const void *target, size_t target_size,
    const LatTbKeySet *runtime_required,
    const LatTbKeySet *static_candidates,
    LatNativeTuMigrationPlan *plan, char *error, size_t error_size)
{
    if (!plan || !data) {
        return fail(error, error_size, "missing migration plan input");
    }
    lat_native_tu_migration_plan_destroy(plan);
    hash_bytes_sha256(data, size, plan->old_native_sha256);

    int result = -1;
    uint64_t changed = 0;
    LatTbKeySet native = {0}, required = {0}, static_keys = {0};
    LatTbKeySet missing_required = {0}, retained_or_required = {0};
    if (lat_native_tu_config_plan(data, size, target, target_size,
            &plan->affected_keys, &changed, error, error_size)) {
        goto out;
    }
    const LatNativeImageHeaderV2 *header = data;
    const LatNativeTbV1 *tbs = (const void *)((const uint8_t *)data +
                                               header->tb_table_offset);
    LatTranslationConfig old_config, target_config;
    const uint8_t *old_bytes = (const uint8_t *)data + size -
                               header->translation_config_size;
    if (lat_translation_config_decode(old_bytes,
            header->translation_config_size, NULL, &old_config,
            error, error_size) ||
        lat_translation_config_decode(target, target_size,
            old_config.build_id, &target_config, error, error_size) ||
        lat_translation_config_digest(&old_config, plan->old_config_sha256,
            error, error_size) ||
        lat_translation_config_digest(&target_config,
            plan->target_config_sha256, error, error_size) ||
        native_key_set(header, tbs, &native, error, error_size) ||
        lat_tb_key_set_difference(&native, &plan->affected_keys,
            &plan->retained_keys, error, error_size) ||
        normalized_key_set(runtime_required, header->guest_sha256, &required,
            error, error_size) ||
        normalized_key_set(static_candidates, header->guest_sha256,
            &static_keys, error, error_size) ||
        lat_tb_key_set_difference(&required, &plan->retained_keys,
            &missing_required, error, error_size) ||
        lat_tb_key_set_union(&plan->affected_keys, &missing_required,
            &plan->compile_required_keys, error, error_size) ||
        lat_tb_key_set_union(&plan->retained_keys,
            &plan->compile_required_keys, &retained_or_required,
            error, error_size) ||
        lat_tb_key_set_difference(&static_keys, &retained_or_required,
            &plan->deferred_static_keys, error, error_size)) {
        goto out;
    }
    plan->changed_fields = changed;
    plan->configuration_contract_complete =
        old_config.compatibility_complete && target_config.compatibility_complete;
    plan->reuse_authorized = false;
    plan->movement_certified = false;
    if (!plan->affected_keys.count && !plan->compile_required_keys.count) {
        plan->kind = LAT_NATIVE_TU_MIGRATION_NOOP;
    } else if (plan->affected_keys.count == native.count) {
        plan->kind = LAT_NATIVE_TU_MIGRATION_FULL;
    } else {
        plan->kind = LAT_NATIVE_TU_MIGRATION_PARTIAL;
    }
    result = 0;
out:
    lat_tb_key_set_destroy(&native);
    lat_tb_key_set_destroy(&required);
    lat_tb_key_set_destroy(&static_keys);
    lat_tb_key_set_destroy(&missing_required);
    lat_tb_key_set_destroy(&retained_or_required);
    if (result) lat_native_tu_migration_plan_destroy(plan);
    return result;
}


static int range_owner(const LatNativeTuV1 *tus, uint64_t count,
                       uint64_t offset, uint64_t length);

static uint64_t align_reuse_offset(uint64_t value)
{
    return (value + 7u) & ~UINT64_C(7);
}

static int decode_reuse_configs(
    const void *old_data, size_t old_size,
    const void *target, size_t target_size,
    LatTranslationConfig *old_config, LatTranslationConfig *target_config,
    uint8_t old_digest[32], uint8_t target_digest[32], uint64_t *changed,
    char *error, size_t error_size)
{
    if (lat_native_image_validate(old_data, old_size, error, error_size)) {
        return -1;
    }
    const LatNativeImageHeaderV2 *header = old_data;
    if (!(header->flags & LAT_NATIVE_IMAGE_CONFIG_VERIFIED) ||
        (header->flags & LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED) ||
        !header->translation_config_size ||
        header->translation_config_size > old_size) {
        return fail(error, error_size,
                    "source native configuration is not verified and complete");
    }
    if (!target || !target_size || target_size > LAT_NATIVE_CONFIG_CAPACITY ||
        lat_translation_config_decode(
            (const uint8_t *)old_data + old_size - header->translation_config_size,
            header->translation_config_size, NULL, old_config,
            error, error_size) ||
        lat_translation_config_decode(target, target_size,
            old_config->build_id, target_config, error, error_size)) {
        return -1;
    }
    if (!old_config->compatibility_complete ||
        !target_config->compatibility_complete ||
        old_config->native_replay_domain || target_config->native_replay_domain ||
        lat_translation_config_digest(old_config, old_digest, error, error_size) ||
        lat_translation_config_digest(target_config, target_digest,
                                      error, error_size) ||
        memcmp(old_digest, header->translation_config_sha256, 32) ||
        lat_translation_config_diff(old_config, target_config, changed,
                                    error, error_size)) {
        if (error && error_size && !error[0]) {
            fail(error, error_size,
                 "native reuse requires complete runtime configurations");
        }
        return -1;
    }
    return 0;
}

int lat_native_tu_prepare_reuse_base(
    const void *old_data, size_t old_size,
    const void *target, size_t target_size,
    const LatTbKeySet *required,
    void **output, size_t *output_size,
    LatTbKeySet *compile_keys,
    LatNativeTuReuseStats *stats,
    char *error, size_t error_size)
{
    if (!old_data || !old_size || !target || !target_size || !required ||
        !output || !output_size || !compile_keys) {
        return fail(error, error_size, "missing native reuse preparation input");
    }
    *output = NULL;
    *output_size = 0;
    memset(compile_keys, 0, sizeof(*compile_keys));
    if (stats) memset(stats, 0, sizeof(*stats));

    int result = -1;
    void *buffer = NULL;
    uint32_t *parents = NULL;
    bool *selected = NULL;
    bool *discard = NULL;
    uint32_t *tu_map = NULL;
    uint32_t *tb_map = NULL;
    GArray *new_tus = NULL;
    GArray *new_tbs = NULL;
    GArray *new_rels = NULL;
    GArray *new_maps = NULL;
    LatTranslationConfig old_config, target_config;
    uint8_t old_digest[32], target_digest[32];
    uint64_t changed = 0;
    LatNativeTuMigrationPlan plan = {0};
    if (decode_reuse_configs(old_data, old_size, target, target_size,
                             &old_config, &target_config, old_digest,
                             target_digest, &changed, error, error_size)) {
        goto out;
    }
    if (!changed) {
        result = fail(error, error_size,
                      "native reuse requires a changed configuration");
        goto out;
    }
    if (lat_native_tu_migration_plan(old_data, old_size, target, target_size,
                                     required, NULL, &plan,
                                     error, error_size)) {
        goto out;
    }
    if (!plan.configuration_contract_complete) {
        result = fail(error, error_size,
                      "native configuration contract is incomplete");
        goto out;
    }
    LatNativeTuExecutionAudit audit;
    if (lat_native_tu_audit_execution(old_data, old_size, &audit,
                                      error, error_size)) {
        goto out;
    }

    const uint8_t *bytes = old_data;
    const LatNativeImageHeaderV2 *h = old_data;
    const LatNativeTbV1 *tbs = (const void *)(bytes + h->tb_table_offset);
    const LatNativeTuV1 *tus = (const void *)(bytes + h->tu_table_offset);
    const LatNativeRelocationV1 *rels =
        (const void *)(bytes + h->relocation_offset);
    const LatNativePcMapV2 *maps = (const void *)(bytes + h->pc_map_offset);
    LatTbKeySet seeds = {0};
    memcpy(seeds.source_sha256, h->guest_sha256, 32);
    if (select_tus(h, tbs, tus, rels, &seeds, changed, &parents, &selected,
                   error, error_size)) {
        goto out;
    }
    discard = g_new0(bool, h->tu_count);
    uint64_t retained_tus = 0;
    for (uint64_t i = 0; i < h->tu_count; i++) {
        discard[i] = selected[root(parents, (uint32_t)i)];
        retained_tus += !discard[i];
    }
    uint64_t retained_tbs = 0;
    for (uint64_t i = 0; i < h->tb_count; i++) {
        retained_tbs += !discard[tbs[i].tu_index];
    }
    if (!retained_tus || !retained_tbs) {
        if (stats) {
            stats->changed_fields = changed;
            stats->retained_tus = retained_tus;
            stats->affected_tus = h->tu_count - retained_tus;
            stats->retained_keys = plan.retained_keys.count;
            stats->compile_keys = plan.compile_required_keys.count;
        }
        result = 1;
        goto out;
    }

    tu_map = g_new(uint32_t, h->tu_count);
    tb_map = g_new(uint32_t, h->tb_count);
    memset(tu_map, 0xff, h->tu_count * sizeof(*tu_map));
    memset(tb_map, 0xff, h->tb_count * sizeof(*tb_map));
    new_tus = g_array_new(FALSE, FALSE, sizeof(LatNativeTuV1));
    new_tbs = g_array_new(FALSE, FALSE, sizeof(LatNativeTbV1));
    new_rels = g_array_new(FALSE, FALSE, sizeof(LatNativeRelocationV1));
    new_maps = g_array_new(FALSE, FALSE, sizeof(LatNativePcMapV2));

    for (uint64_t i = 0; i < h->tu_count; i++) {
        if (discard[i]) continue;
        tu_map[i] = new_tus->len;
        g_array_append_val(new_tus, tus[i]);
    }
    for (uint64_t i = 0; i < h->tb_count; i++) {
        if (discard[tbs[i].tu_index]) continue;
        LatNativeTbV1 tb = tbs[i];
        tb.tu_index = tu_map[tb.tu_index];
        tb_map[i] = new_tbs->len;
        g_array_append_val(new_tbs, tb);
    }
    for (uint64_t i = 0; i < h->relocation_count; i++) {
        int owner = patch_owner(tus, h->tu_count, &rels[i]);
        if (owner < 0) {
            result = fail(error, error_size,
                          "native reuse relocation has no TU owner");
            goto out;
        }
        if (discard[owner]) continue;
        LatNativeRelocationV1 rel = rels[i];
        if (rel.physical_target_plus_one) {
            if (rel.physical_target_plus_one > h->tb_count ||
                tb_map[rel.physical_target_plus_one - 1] == UINT32_MAX) {
                result = fail(error, error_size,
                              "retained native relocation targets discarded TB");
                goto out;
            }
            rel.physical_target_plus_one =
                tb_map[rel.physical_target_plus_one - 1] + 1;
        }
        g_array_append_val(new_rels, rel);
    }
    for (uint64_t i = 0; i < h->pc_map_count; i++) {
        LatNativePcMapV2 map = maps[i];
        if (map.host_offset_end <= map.host_offset_begin ||
            map.host_offset_end > h->code_size) {
            result = fail(error, error_size, "invalid retained PC map range");
            goto out;
        }
        int owner = range_owner(tus, h->tu_count, map.host_offset_begin,
                                map.host_offset_end - map.host_offset_begin);
        if (owner < 0) {
            result = fail(error, error_size,
                          "retained PC map has no complete TU owner");
            goto out;
        }
        if (discard[owner]) continue;
        g_array_append_val(new_maps, map);
    }

    LatNativeImageHeaderV2 header = *h;
    header.flags = (h->flags & ~(LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED |
                                 LAT_NATIVE_IMAGE_CONFIG_VERIFIED)) |
                   LAT_NATIVE_IMAGE_CONFIG_VERIFIED;
    memcpy(header.translation_config_sha256, target_digest, 32);
    header.translation_config_size = target_size;
    header.translation_config_projection = 1;
    if (h->code_offset > UINT64_MAX - h->code_size ||
        h->code_offset + h->code_size > UINT64_MAX - 7) {
        result = fail(error, error_size, "retained native code layout overflows");
        goto out;
    }
    header.tb_table_offset = align_reuse_offset(h->code_offset + h->code_size);
    header.tb_count = new_tbs->len;
    if ((uint64_t)new_tbs->len >
        (UINT64_MAX - header.tb_table_offset) / sizeof(LatNativeTbV1)) {
        result = fail(error, error_size, "retained TB table overflows");
        goto out;
    }
    header.relocation_offset = header.tb_table_offset +
        (uint64_t)new_tbs->len * sizeof(LatNativeTbV1);
    header.relocation_count = new_rels->len;
    if ((uint64_t)new_rels->len >
        (UINT64_MAX - header.relocation_offset) / sizeof(LatNativeRelocationV1)) {
        result = fail(error, error_size, "retained relocation table overflows");
        goto out;
    }
    header.pc_map_offset = header.relocation_offset +
        (uint64_t)new_rels->len * sizeof(LatNativeRelocationV1);
    header.pc_map_count = new_maps->len;
    if ((uint64_t)new_maps->len >
        (UINT64_MAX - header.pc_map_offset) / sizeof(LatNativePcMapV2)) {
        result = fail(error, error_size, "retained PC map table overflows");
        goto out;
    }
    header.tu_table_offset = header.pc_map_offset +
        (uint64_t)new_maps->len * sizeof(LatNativePcMapV2);
    header.tu_count = new_tus->len;
    if ((uint64_t)new_tus->len >
        (UINT64_MAX - header.tu_table_offset) / sizeof(LatNativeTuV1)) {
        result = fail(error, error_size, "retained TU table overflows");
        goto out;
    }
    uint64_t tables_end = header.tu_table_offset +
        (uint64_t)new_tus->len * sizeof(LatNativeTuV1);
    if (tables_end > SIZE_MAX || target_size > SIZE_MAX - tables_end) {
        result = fail(error, error_size, "retained native image is too large");
        goto out;
    }
    size_t length = (size_t)(tables_end + target_size);
    buffer = g_malloc0(length);
    memcpy(buffer, &header, sizeof(header));
    memcpy((uint8_t *)buffer + h->guest_image_offset,
           bytes + h->guest_image_offset, h->guest_image_size);
    memcpy((uint8_t *)buffer + h->code_offset, bytes + h->code_offset,
           h->code_size);
    memcpy((uint8_t *)buffer + header.tb_table_offset, new_tbs->data,
           new_tbs->len * sizeof(LatNativeTbV1));
    if (new_rels->len) {
        memcpy((uint8_t *)buffer + header.relocation_offset, new_rels->data,
               new_rels->len * sizeof(LatNativeRelocationV1));
    }
    if (new_maps->len) {
        memcpy((uint8_t *)buffer + header.pc_map_offset, new_maps->data,
               new_maps->len * sizeof(LatNativePcMapV2));
    }
    memcpy((uint8_t *)buffer + header.tu_table_offset, new_tus->data,
           new_tus->len * sizeof(LatNativeTuV1));
    memcpy((uint8_t *)buffer + tables_end, target, target_size);
    if (lat_native_image_validate(buffer, length, error, error_size)) {
        result = -1;
        goto out;
    }
    LatNativeTuExecutionAudit retained_audit;
    if (lat_native_tu_audit_execution(buffer, length, &retained_audit,
                                      error, error_size)) {
        result = -1;
        goto out;
    }
    *compile_keys = plan.compile_required_keys;
    memset(&plan.compile_required_keys, 0, sizeof(plan.compile_required_keys));
    if (stats) {
        stats->changed_fields = changed;
        stats->retained_tus = retained_tus;
        stats->affected_tus = h->tu_count - retained_tus;
        stats->retained_keys = plan.retained_keys.count;
        stats->compile_keys = compile_keys->count;
    }
    *output = buffer;
    *output_size = length;
    buffer = NULL;
    result = 0;
out:
    if (new_maps) g_array_unref(new_maps);
    if (new_rels) g_array_unref(new_rels);
    if (new_tbs) g_array_unref(new_tbs);
    if (new_tus) g_array_unref(new_tus);
    g_free(tb_map);
    g_free(tu_map);
    g_free(discard);
    g_free(selected);
    g_free(parents);
    g_free(buffer);
    if (result) lat_tb_key_set_destroy(compile_keys);
    lat_native_tu_migration_plan_destroy(&plan);
    return result;
}

static int image_key_set(const void *data, size_t size,
                         LatTbKeySet *keys, char *error, size_t error_size)
{
    if (lat_native_image_validate(data, size, error, error_size)) return -1;
    const LatNativeImageHeaderV2 *header = data;
    const LatNativeTbV1 *tbs =
        (const void *)((const uint8_t *)data + header->tb_table_offset);
    return native_key_set(header, tbs, keys, error, error_size);
}

int lat_native_tu_merge_reuse_delta(
    const void *old_data, size_t old_size,
    const void *base_data, size_t base_size,
    const void *delta_data, size_t delta_size,
    const void *target, size_t target_size,
    const LatTbKeySet *required,
    void **output, size_t *output_size,
    LatNativeTuReuseStats *stats,
    char *error, size_t error_size)
{
    if (!old_data || !old_size || !base_data || !base_size ||
        !delta_data || !delta_size || !target || !target_size ||
        !required || !output || !output_size) {
        return fail(error, error_size, "missing native reuse merge input");
    }
    *output = NULL;
    *output_size = 0;
    if (stats) memset(stats, 0, sizeof(*stats));
    int result = -1;
    void *merged = NULL;
    size_t merged_size = 0;
    LatTranslationConfig old_config, target_config;
    uint8_t old_digest[32], target_digest[32];
    uint64_t changed = 0;
    LatNativeTuMigrationPlan plan = {0};
    LatTbKeySet base_keys = {0}, delta_keys = {0}, delta_without_retained = {0};
    LatTbKeySet base_extra = {0}, base_missing = {0}, collisions = {0};
    LatTbKeySet delta_missing = {0}, delta_extra = {0};
    if (decode_reuse_configs(old_data, old_size, target, target_size,
                             &old_config, &target_config, old_digest,
                             target_digest, &changed, error, error_size)) {
        goto out;
    }
    if (!changed) {
        result = fail(error, error_size,
                      "native reuse requires a changed configuration");
        goto out;
    }
    if (lat_native_tu_migration_plan(old_data, old_size, target, target_size,
                                     required, NULL, &plan,
                                     error, error_size)) {
        goto out;
    }
    if (!plan.configuration_contract_complete) {
        result = fail(error, error_size,
                      "native configuration contract is incomplete");
        goto out;
    }
    if (lat_native_image_validate(base_data, base_size, error, error_size) ||
        lat_native_image_validate(delta_data, delta_size, error, error_size)) {
        goto out;
    }
    const LatNativeImageHeaderV2 *base_header = base_data;
    const LatNativeImageHeaderV2 *delta_header = delta_data;
    if (!(base_header->flags & LAT_NATIVE_IMAGE_CONFIG_VERIFIED) ||
        !(delta_header->flags & LAT_NATIVE_IMAGE_CONFIG_VERIFIED) ||
        memcmp(base_header->translation_config_sha256, target_digest, 32) ||
        memcmp(delta_header->translation_config_sha256, target_digest, 32) ||
        memcmp(base_header->guest_sha256, delta_header->guest_sha256, 32) ||
        base_header->preferred_guest_base != delta_header->preferred_guest_base ||
        strcmp(base_header->lat_build_id, delta_header->lat_build_id)) {
        result = fail(error, error_size,
                      "native reuse parts are not verified target images");
        goto out;
    }
    if (image_key_set(base_data, base_size, &base_keys, error, error_size) ||
        image_key_set(delta_data, delta_size, &delta_keys, error, error_size) ||
        lat_tb_key_set_difference(&base_keys, &plan.retained_keys,
                                  &base_extra, error, error_size) ||
        lat_tb_key_set_difference(&plan.retained_keys, &base_keys,
                                  &base_missing, error, error_size) ||
        lat_tb_key_set_difference(&delta_keys, &plan.retained_keys,
                                  &delta_without_retained, error, error_size) ||
        lat_tb_key_set_difference(&delta_keys, &delta_without_retained,
                                  &collisions, error, error_size) ||
        lat_tb_key_set_difference(&plan.compile_required_keys, &delta_keys,
                                  &delta_missing, error, error_size) ||
        lat_tb_key_set_difference(&delta_keys, &plan.compile_required_keys,
                                  &delta_extra, error, error_size)) {
        goto out;
    }
    if (base_extra.count || base_missing.count || collisions.count ||
        delta_missing.count || delta_extra.count) {
        result = fail(error, error_size,
                      "native reuse key partition mismatch: base_extra=%zu"
                      " base_missing=%zu collisions=%zu delta_missing=%zu"
                      " delta_extra=%zu", base_extra.count, base_missing.count,
                      collisions.count, delta_missing.count, delta_extra.count);
        goto out;
    }
    if (lat_native_image_merge_memory(base_data, base_size,
                                      delta_data, delta_size,
                                      &merged, &merged_size,
                                      error, error_size)) {
        goto out;
    }
    LatNativeTuExecutionAudit audit;
    if (lat_native_tu_audit_execution(merged, merged_size, &audit,
                                      error, error_size)) {
        goto out;
    }
    if (stats) {
        stats->changed_fields = changed;
        stats->retained_tus = base_header->tu_count;
        stats->affected_tus = delta_header->tu_count;
        stats->retained_keys = plan.retained_keys.count;
        stats->compile_keys = plan.compile_required_keys.count;
    }
    *output = merged;
    *output_size = merged_size;
    merged = NULL;
    result = 0;
out:
    free(merged);
    lat_tb_key_set_destroy(&base_keys);
    lat_tb_key_set_destroy(&delta_keys);
    lat_tb_key_set_destroy(&delta_without_retained);
    lat_tb_key_set_destroy(&base_extra);
    lat_tb_key_set_destroy(&base_missing);
    lat_tb_key_set_destroy(&collisions);
    lat_tb_key_set_destroy(&delta_missing);
    lat_tb_key_set_destroy(&delta_extra);
    lat_native_tu_migration_plan_destroy(&plan);
    return result;
}

void lat_native_tu_migration_binding_destroy(
    LatNativeTuMigrationBinding *binding)
{
    if (!binding) return;
    lat_tb_key_set_destroy(&binding->delta_keys);
    lat_tb_key_set_destroy(&binding->collision_keys);
    lat_tb_key_set_destroy(&binding->missing_required_keys);
    memset(binding, 0, sizeof(*binding));
}

int lat_native_tu_migration_bind_delta(const void *old_data, size_t old_size,
    const void *delta_data, size_t delta_size,
    const LatNativeTuMigrationPlan *plan,
    LatNativeTuMigrationBinding *binding, char *error, size_t error_size)
{
    if (!old_data || !delta_data || !plan || !binding) {
        return fail(error, error_size, "missing migration binding input");
    }
    lat_native_tu_migration_binding_destroy(binding);
    if (lat_native_image_validate(old_data, old_size, error, error_size) ||
        lat_native_image_validate(delta_data, delta_size, error, error_size)) {
        goto failed;
    }
    const LatNativeImageHeaderV2 *old_header = old_data;
    const LatNativeImageHeaderV2 *delta_header = delta_data;
    uint8_t old_native_sha256[32];
    hash_bytes_sha256(old_data, old_size, old_native_sha256);
    if (!(delta_header->flags & LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED) ||
        memcmp(old_header->guest_sha256, delta_header->guest_sha256, 32) ||
        memcmp(old_header->lat_build_id, delta_header->lat_build_id,
               sizeof(old_header->lat_build_id)) ||
        old_header->preferred_guest_base != delta_header->preferred_guest_base ||
        memcmp(old_native_sha256, plan->old_native_sha256, 32) ||
        memcmp(old_header->translation_config_sha256,
               plan->old_config_sha256, 32) ||
        memcmp(delta_header->translation_config_sha256,
               plan->target_config_sha256, 32)) {
        fail(error, error_size,
             "target delta source, build, base, or configuration identity mismatch");
        goto failed;
    }
    const LatTbKeySet *plan_sets[] = {
        &plan->affected_keys, &plan->retained_keys,
        &plan->compile_required_keys, &plan->deferred_static_keys,
    };
    for (size_t i = 0; i < G_N_ELEMENTS(plan_sets); i++) {
        if (memcmp(plan_sets[i]->source_sha256,
                   old_header->guest_sha256, 32)) {
            fail(error, error_size, "migration plan source identity mismatch");
            goto failed;
        }
    }

    const LatNativeTbV1 *delta_tbs = (const void *)((const uint8_t *)delta_data +
                                                     delta_header->tb_table_offset);
    LatTbKeySet delta_without_retained = {0};
    if (native_key_set(delta_header, delta_tbs, &binding->delta_keys,
                       error, error_size) ||
        lat_tb_key_set_difference(&binding->delta_keys, &plan->retained_keys,
            &delta_without_retained, error, error_size) ||
        lat_tb_key_set_difference(&binding->delta_keys, &delta_without_retained,
            &binding->collision_keys, error, error_size) ||
        lat_tb_key_set_difference(&plan->compile_required_keys,
            &binding->delta_keys, &binding->missing_required_keys,
            error, error_size)) {
        lat_tb_key_set_destroy(&delta_without_retained);
        goto failed;
    }
    lat_tb_key_set_destroy(&delta_without_retained);
    binding->covers_required_keys = !binding->missing_required_keys.count;
    if (binding->collision_keys.count) {
        binding->status = LAT_NATIVE_TU_MIGRATION_BIND_EXPAND_AND_RECOMPILE;
    } else if (!binding->covers_required_keys) {
        binding->status = LAT_NATIVE_TU_MIGRATION_BIND_REJECT;
    } else {
        binding->status = LAT_NATIVE_TU_MIGRATION_BIND_READY;
    }
    return 0;

failed:
    lat_native_tu_migration_binding_destroy(binding);
    return -1;
}

static bool key_sets_equal(const LatTbKeySet *left, const LatTbKeySet *right)
{
    return left && right && left->count == right->count &&
        !memcmp(left->source_sha256, right->source_sha256, 32) &&
        (!left->count ||
         !memcmp(left->keys, right->keys, left->count * sizeof(LatTbKey)));
}

void lat_native_tu_migration_candidate_destroy(
    LatNativeTuMigrationCandidate *candidate)
{
    if (!candidate) return;
    g_free(candidate->retained_native);
    g_free(candidate->replacement_native);
    lat_tb_key_set_destroy(&candidate->retained_keys);
    lat_tb_key_set_destroy(&candidate->replacement_keys);
    memset(candidate, 0, sizeof(*candidate));
}

int lat_native_tu_migration_prepare_candidate(
    const void *old_data, size_t old_size,
    const void *delta_data, size_t delta_size,
    const LatNativeTuMigrationPlan *plan,
    const LatNativeTuMigrationBinding *binding,
    LatNativeTuMigrationCandidate *candidate,
    char *error, size_t error_size)
{
    if (!old_data || !delta_data || !plan || !binding || !candidate) {
        return fail(error, error_size, "missing migration candidate input");
    }
    lat_native_tu_migration_candidate_destroy(candidate);
    if (binding->status != LAT_NATIVE_TU_MIGRATION_BIND_READY ||
        !binding->covers_required_keys || plan->kind ==
            LAT_NATIVE_TU_MIGRATION_NOOP) {
        return fail(error, error_size,
                    "migration candidate requires a READY binding");
    }
    if (lat_native_image_validate(old_data, old_size, error, error_size) ||
        lat_native_image_validate(delta_data, delta_size, error, error_size)) {
        goto failed;
    }
    const LatNativeImageHeaderV2 *old_header = old_data;
    const LatNativeImageHeaderV2 *delta_header = delta_data;
    uint8_t old_native_sha256[32];
    hash_bytes_sha256(old_data, old_size, old_native_sha256);
    if (!(delta_header->flags & LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED) ||
        memcmp(old_header->guest_sha256, delta_header->guest_sha256, 32) ||
        memcmp(old_header->lat_build_id, delta_header->lat_build_id,
               sizeof(old_header->lat_build_id)) ||
        old_header->preferred_guest_base != delta_header->preferred_guest_base ||
        memcmp(old_native_sha256, plan->old_native_sha256, 32) ||
        memcmp(old_header->translation_config_sha256,
               plan->old_config_sha256, 32) ||
        memcmp(delta_header->translation_config_sha256,
               plan->target_config_sha256, 32)) {
        fail(error, error_size,
             "migration candidate input identity mismatch");
        goto failed;
    }
    const LatTbKeySet *plan_sets[] = {
        &plan->affected_keys, &plan->retained_keys,
        &plan->compile_required_keys, &plan->deferred_static_keys,
    };
    for (size_t i = 0; i < G_N_ELEMENTS(plan_sets); i++) {
        if (memcmp(plan_sets[i]->source_sha256,
                   old_header->guest_sha256, 32)) {
            fail(error, error_size, "migration plan source identity mismatch");
            goto failed;
        }
    }

    hash_bytes_sha256(old_data, old_size, candidate->old_native_sha256);
    hash_bytes_sha256(delta_data, delta_size, candidate->delta_native_sha256);
    memcpy(candidate->old_config_sha256, plan->old_config_sha256, 32);
    memcpy(candidate->target_config_sha256, plan->target_config_sha256, 32);
#ifdef CONFIG_LOONGARCH_NEW_WORLD
    candidate->replacement_native = g_memdup2(delta_data, delta_size);
#else
    candidate->replacement_native = g_memdup(delta_data, delta_size);
#endif
    candidate->replacement_native_size = delta_size;
    const LatNativeTbV1 *delta_tbs = (const void *)((const uint8_t *)delta_data +
                                                     delta_header->tb_table_offset);
    if (native_key_set(delta_header, delta_tbs, &candidate->replacement_keys,
                       error, error_size)) {
        goto failed;
    }
    if (!key_sets_equal(&candidate->replacement_keys, &binding->delta_keys)) {
        fail(error, error_size,
             "binding does not describe the supplied target delta");
        goto failed;
    }

    if (plan->retained_keys.count) {
        if (lat_native_tu_extract(old_data, old_size, &plan->affected_keys,
                &candidate->retained_native, &candidate->retained_native_size,
                error, error_size) ||
            lat_native_image_validate(candidate->retained_native,
                candidate->retained_native_size, error, error_size)) {
            goto failed;
        }
        const LatNativeImageHeaderV2 *retained_header =
            candidate->retained_native;
        const LatNativeTbV1 *retained_tbs = (const void *)(
            (const uint8_t *)candidate->retained_native +
            retained_header->tb_table_offset);
        if (native_key_set(retained_header, retained_tbs,
                &candidate->retained_keys, error, error_size)) {
            goto failed;
        }
        if (!key_sets_equal(&candidate->retained_keys, &plan->retained_keys)) {
            fail(error, error_size,
                 "retained extraction does not match the migration plan");
            goto failed;
        }
    } else if (plan->affected_keys.count) {
        const LatNativeImageHeaderV2 *old_header_for_keys = old_data;
        const LatNativeTbV1 *old_tbs = (const void *)((const uint8_t *)old_data +
                                                       old_header_for_keys->tb_table_offset);
        LatTbKeySet old_keys = {0};
        if (native_key_set(old_header_for_keys, old_tbs, &old_keys,
                           error, error_size)) {
            lat_tb_key_set_destroy(&old_keys);
            goto failed;
        }
        if (!key_sets_equal(&old_keys, &plan->affected_keys)) {
            lat_tb_key_set_destroy(&old_keys);
            fail(error, error_size,
                 "full replacement plan does not remove all old keys");
            goto failed;
        }
        lat_tb_key_set_destroy(&old_keys);
    }
    if (!candidate->retained_keys.count) {
        memcpy(candidate->retained_keys.source_sha256,
               old_header->guest_sha256, 32);
    }
    LatTbKeySet delta_without_retained = {0};
    LatTbKeySet collision = {0}, missing_required = {0};
    if (lat_tb_key_set_difference(&candidate->replacement_keys,
            &candidate->retained_keys, &delta_without_retained,
            error, error_size) ||
        lat_tb_key_set_difference(&candidate->replacement_keys,
            &delta_without_retained, &collision, error, error_size) ||
        lat_tb_key_set_difference(&plan->compile_required_keys,
            &candidate->replacement_keys, &missing_required,
            error, error_size)) {
        lat_tb_key_set_destroy(&delta_without_retained);
        lat_tb_key_set_destroy(&collision);
        lat_tb_key_set_destroy(&missing_required);
        goto failed;
    }
    bool valid = !collision.count && !missing_required.count;
    lat_tb_key_set_destroy(&delta_without_retained);
    lat_tb_key_set_destroy(&collision);
    lat_tb_key_set_destroy(&missing_required);
    if (!valid) {
        fail(error, error_size,
             "candidate parts have retained collisions or required-key gaps");
        goto failed;
    }
    return 0;

failed:
    lat_native_tu_migration_candidate_destroy(candidate);
    return -1;
}

typedef struct ExtractRange {
    uint64_t old_offset, size, new_offset;
} ExtractRange;

static int range_owner(const LatNativeTuV1 *tus, uint64_t count,
                        uint64_t begin, uint64_t length)
{
    uint64_t left = 0, right = count;
    while (left < right) {
        uint64_t mid = left + (right - left) / 2;
        if (tus[mid].code_offset <= begin) left = mid + 1;
        else right = mid;
    }
    if (!left || !length) return -1;
    const LatNativeTuV1 *tu = &tus[left - 1];
    uint64_t offset = begin - tu->code_offset;
    return offset < tu->code_size && length <= tu->code_size - offset ?
        (int)(left - 1) : -1;
}

static int append_range(GByteArray *code, const uint8_t *old,
    uint64_t offset, uint64_t length, uint32_t alignment, uint64_t *destination)
{
    uint64_t start = ((uint64_t)code->len + alignment - 1) &
                     ~((uint64_t)alignment - 1);
    if (start > G_MAXUINT || length > G_MAXUINT - start) return -1;
    guint previous = code->len;
    g_byte_array_set_size(code, start + length);
    memset(code->data + previous, 0, start - previous);
    memcpy(code->data + start, old + offset, length);
    *destination = start;
    return 0;
}

int lat_native_tu_extract(const void *data, size_t size,
    const LatTbKeySet *remove, void **output, size_t *output_size,
    char *error, size_t error_size)
{
    if (!output || !output_size) {
        return fail(error, error_size, "missing TU extraction output");
    }
    *output = NULL;
    *output_size = 0;
    LatTbKeySet closed = {0};
    if (lat_native_tu_plan(data, size, remove, &closed, error, error_size)) return -1;
    const LatNativeImageHeaderV2 *h = data;
    if (!(h->flags & LAT_NATIVE_IMAGE_CONFIG_UNVERIFIED)) {
        lat_tb_key_set_destroy(&closed);
        return fail(error, error_size, "TU extraction requires quarantined configuration replay");
    }
    LatNativeTuExecutionAudit execution;
    if (lat_native_tu_audit_execution(data, size, &execution, error, error_size)) {
        lat_tb_key_set_destroy(&closed);
        return -1;
    }
    const uint8_t *bytes = data, *old_code = bytes + h->code_offset;
    const LatNativeTuV1 *tus = (const void *)(bytes + h->tu_table_offset);
    const LatNativeTbV1 *tbs = (const void *)(bytes + h->tb_table_offset);
    const LatNativeRelocationV1 *rels = (const void *)(bytes + h->relocation_offset);
    const LatNativePcMapV2 *maps = (const void *)(bytes + h->pc_map_offset);
    g_autofree bool *discard = g_new0(bool, h->tu_count);
    g_autofree uint32_t *tu_indices = g_new(uint32_t, h->tu_count);
    g_autofree uint32_t *tb_indices = g_new0(uint32_t, h->tb_count);
    g_autofree uint64_t *offsets = g_new0(uint64_t, h->tu_count);
    g_autoptr(GByteArray) code = g_byte_array_new();
    g_autoptr(GArray) new_tus = g_array_new(FALSE, FALSE, sizeof(LatNativeTuV1));
    g_autoptr(GArray) new_tbs = g_array_new(FALSE, FALSE, sizeof(LatNativeTbV1));
    g_autoptr(GArray) new_rels = g_array_new(FALSE, FALSE, sizeof(LatNativeRelocationV1));
    g_autoptr(GArray) new_maps = g_array_new(FALSE, FALSE, sizeof(LatNativePcMapV2));
    g_autoptr(GArray) objects = g_array_new(FALSE, FALSE, sizeof(ExtractRange));
    g_autofree uint8_t *buffer = NULL;
    size_t key = 0;
    for (uint64_t i = 0; i < h->tb_count; i++) {
        uint64_t rva = tbs[i].guest_pc - h->preferred_guest_base;
        while (key < closed.count && closed.keys[key].guest_rva < rva) key++;
        if (key < closed.count && closed.keys[key].guest_rva == rva) {
            discard[tbs[i].tu_index] = true;
        }
    }
    lat_tb_key_set_destroy(&closed);
    for (uint64_t i = 0; i < h->tu_count; i++) {
        tu_indices[i] = UINT32_MAX;
        if (discard[i]) continue;
        LatNativeTuV1 tu = tus[i];
        if (append_range(code, old_code, tu.code_offset, tu.code_size, 32,
                         &offsets[i])) goto too_large;
        tu_indices[i] = new_tus->len;
        tu.search_offset = offsets[i] + tu.search_offset - tu.code_offset;
        tu.code_offset = offsets[i];
        g_array_append_val(new_tus, tu);
    }
    for (uint64_t i = 0; i < h->tb_count; i++) {
        if (discard[tbs[i].tu_index]) continue;
        LatNativeTbV1 tb = tbs[i];
        tb.code_offset = offsets[tb.tu_index] + tb.code_offset -
                         tus[tb.tu_index].code_offset;
        tb.tu_index = tu_indices[tb.tu_index];
        g_array_append_val(new_tbs, tb);
        tb_indices[i] = new_tbs->len;
    }
    if (!new_tbs->len) {
        return fail(error, error_size, "empty TU complement has no native image representation");
    }
    for (uint64_t i = 0; i < h->relocation_count; i++) {
        LatNativeRelocationV1 rel = rels[i];
        int owner = range_owner(tus, h->tu_count, rel.code_offset, rel.slots * 4);
        if (owner < 0) return fail(error, error_size, "extracted patch has no complete TU owner");
        if (discard[owner]) continue;
        rel.code_offset = offsets[owner] + rel.code_offset - tus[owner].code_offset;
        if (rel.physical_target_plus_one) {
            rel.physical_target_plus_one = tb_indices[rel.physical_target_plus_one - 1];
            if (!rel.physical_target_plus_one) {
                return fail(error, error_size, "extracted patch targets removed physical TB");
            }
        }
        if (rel.kind == LAT_NATIVE_RELOC_IMAGE_DATA) {
            uint64_t destination = UINT64_MAX;
            for (guint j = 0; j < objects->len; j++) {
                const ExtractRange *object = &g_array_index(objects, ExtractRange, j);
                if (object->old_offset == rel.data_object_offset) {
                    destination = object->new_offset;
                    break;
                }
            }
            if (destination == UINT64_MAX) {
                if (append_range(code, old_code, rel.data_object_offset,
                        rel.data_object_size, rel.data_object_alignment,
                        &destination)) goto too_large;
                ExtractRange object = {rel.data_object_offset,
                    rel.data_object_size, destination};
                g_array_append_val(objects, object);
            }
            rel.addend = destination + (uint64_t)rel.addend - rel.data_object_offset;
            rel.data_object_offset = destination;
        }
        g_array_append_val(new_rels, rel);
    }
    for (uint64_t i = 0; i < h->pc_map_count; i++) {
        LatNativePcMapV2 map = maps[i];
        int owner = range_owner(tus, h->tu_count, map.host_offset_begin,
                                map.host_offset_end - map.host_offset_begin);
        if (owner < 0) return fail(error, error_size, "extracted PC map has no complete TU owner");
        if (discard[owner]) continue;
        map.host_offset_begin = offsets[owner] + map.host_offset_begin - tus[owner].code_offset;
        map.host_offset_end = offsets[owner] + map.host_offset_end - tus[owner].code_offset;
        g_array_append_val(new_maps, map);
    }
    LatNativeImageHeaderV2 result = *h;
    result.guest_image_offset = sizeof(result);
    result.code_offset = (sizeof(result) + h->guest_image_size + 7) & ~UINT64_C(7);
    result.code_size = code->len;
    result.tb_table_offset = (result.code_offset + code->len + 7) & ~UINT64_C(7);
    result.tb_count = new_tbs->len;
    result.relocation_offset = result.tb_table_offset + (uint64_t)new_tbs->len * sizeof(LatNativeTbV1);
    result.relocation_count = new_rels->len;
    result.pc_map_offset = result.relocation_offset + (uint64_t)new_rels->len * sizeof(LatNativeRelocationV1);
    result.pc_map_count = new_maps->len;
    result.tu_table_offset = result.pc_map_offset + (uint64_t)new_maps->len * sizeof(LatNativePcMapV2);
    result.tu_count = new_tus->len;
    uint64_t length = result.tu_table_offset + (uint64_t)new_tus->len * sizeof(LatNativeTuV1) + h->translation_config_size;
    if (length > SIZE_MAX || length < result.tu_table_offset) goto too_large;
    buffer = g_malloc0(length);
    memcpy(buffer, &result, sizeof(result));
    memcpy(buffer + result.guest_image_offset, bytes + h->guest_image_offset, h->guest_image_size);
    memcpy(buffer + result.code_offset, code->data, code->len);
    memcpy(buffer + result.tb_table_offset, new_tbs->data, new_tbs->len * sizeof(LatNativeTbV1));
    if (new_rels->len) memcpy(buffer + result.relocation_offset, new_rels->data, new_rels->len * sizeof(LatNativeRelocationV1));
    if (new_maps->len) memcpy(buffer + result.pc_map_offset, new_maps->data, new_maps->len * sizeof(LatNativePcMapV2));
    memcpy(buffer + result.tu_table_offset, new_tus->data, new_tus->len * sizeof(LatNativeTuV1));
    memcpy(buffer + length - h->translation_config_size,
           bytes + size - h->translation_config_size, h->translation_config_size);
    if (lat_native_tu_audit_execution(buffer, length, &execution, error, error_size)) return -1;
    *output = g_steal_pointer(&buffer);
    *output_size = length;
    return 0;
too_large:
    return fail(error, error_size, "extracted native image is too large");
}
