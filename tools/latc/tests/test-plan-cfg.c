#include "lat-file-digest.h"
#include "plan-cfg.h"
#include "tbset.h"
#include "module-pack.h"
#include "lat-translation-config.h"
#include "latc-build-id.h"
#include "latc-translation-capabilities.h"

#include <assert.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>

static void compare_cfg(const CfgProgram *a, const CfgProgram *b)
{
#define SAME(field) assert(a->field == b->field)
    SAME(function_count);
    SAME(tb_count);
    SAME(edge_count);
    SAME(exec_range_count);
    SAME(inbound_count);
    SAME(open_function_count);
    SAME(error_function_count);
    SAME(resolved_jump_tables);
    SAME(resolved_jump_table_targets);
    for (size_t i = 0; i < a->function_count; i++) {
        assert(!strcmp(a->functions[i].name, b->functions[i].name));
        SAME(functions[i].start); SAME(functions[i].size);
        SAME(functions[i].first_tb); SAME(functions[i].tb_count);
        SAME(functions[i].status);
    }
    for (size_t i = 0; i < a->tb_count; i++) {
        SAME(tbs[i].start); SAME(tbs[i].end); SAME(tbs[i].terminator_pc);
        SAME(tbs[i].first_edge); SAME(tbs[i].edge_count); SAME(tbs[i].terminator);
        SAME(tbs[i].selected); SAME(tbs[i].observed); SAME(tbs[i].semantic_flags);
        SAME(tbs[i].noreturn_call);
    }
    for (size_t i = 0; i < a->edge_count; i++) {
        SAME(edges[i].from); SAME(edges[i].to); SAME(edges[i].kind);
        SAME(edges[i].resolution);
    }
    for (size_t i = 0; i < a->exec_range_count; i++) {
        SAME(exec_ranges[i].start); SAME(exec_ranges[i].size);
    }
    for (size_t i = 0; i < a->inbound_count; i++) {
        SAME(inbound[i].source); SAME(inbound[i].target);
    }
#undef SAME
}

static void file_digest(const char *path, uint8_t digest[32])
{
    g_autofree char *data = NULL;
    gsize size, length = 32;
    assert(g_file_get_contents(path, &data, &size, NULL));
    LatFileDigest *sum = lat_file_digest_new();
    lat_file_digest_update(sum, (const uint8_t *)data, size);
    lat_file_digest_get(sum, digest, &length);
    lat_file_digest_free(sum);
}

int main(int argc, char **argv)
{
    if (argc == 3) {
        LatTranslationConfig config;
        GBytes *bytes = NULL;
        assert(!lat_translation_config_init(&config, LATC_BUILD_ID,
                                             LAT_CONFIG_ABI_X86_64, 1, NULL, 0));
        config.compatibility_complete = true;
        config.values[LAT_CONFIG_PARALLEL] = 1;
        config.values[LAT_CONFIG_AVX512_SUPPORTED] = LATC_TRANSLATOR_AVX512_SUPPORTED;
        if (!strcmp(argv[1], "make-other-config")) config.features[0] = 1;
        assert(!lat_translation_config_encode(&config, &bytes, NULL, 0));
        gsize size;
        const char *data = g_bytes_get_data(bytes, &size);
        assert(g_file_set_contents(argv[2], data, size, NULL));
        g_bytes_unref(bytes);
        return 0;
    }
    assert(argc >= 6);
    const char *source = argv[1], *input = argv[2], *artifact = argv[3];
    LatcPlanCfgIdentity identity = {.analysis_options = LATC_PLAN_CFG_JUMP_TABLES};
    file_digest(source, identity.source);
    file_digest(input, identity.input_tbset);
    char error[256] = {0};
    assert(!latc_plan_cfg_config_digest(argv[4], identity.translation_config,
                                        error, sizeof(error)));
    CfgProgram original = {0}, loaded = {0};
    int result = latc_plan_cfg_read(artifact, &identity, NULL, &loaded, error, sizeof(error));
    if (!strcmp(argv[5], "reject")) {
        assert(result != 0);
        fprintf(stderr, "%s\n", error);
        return 0;
    }
    if (result) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    CfgAnalyzeOptions options = {.resolve_jump_tables = true};
    assert(!cfg_analyze_elf(source, &options, &original, error, sizeof(error)));
    compare_cfg(&original, &loaded);
    size_t original_count = original.tb_count;
    size_t ac[3], bc[3];
    uint8_t digest[32];
    assert(!latc_tbset_apply(input, source, &original, true, &ac[0], &ac[1], &ac[2],
                            digest, error, sizeof(error)));
    assert(!latc_tbset_apply(input, source, &loaded, true, &bc[0], &bc[1], &bc[2],
                            digest, error, sizeof(error)));
    assert(!memcmp(ac, bc, sizeof(ac)));
    compare_cfg(&original, &loaded);
    printf("roundtrip and apply passed, tbs=%zu added=%zu inbound=%zu jump_tables=%zu\n",
           loaded.tb_count, loaded.tb_count - original_count, loaded.inbound_count,
           loaded.resolved_jump_tables);
    if (argc == 9) {
        const char *native = argv[6];
        assert(!lat_aot_v2_emit_module_sources_with_cfg(native, argv[7], &original,
                                                       digest, error, sizeof(error)));
        assert(!lat_aot_v2_emit_module_sources_with_cfg(native, argv[8], &loaded,
                                                       digest, error, sizeof(error)));
    }
    if (argc == 7) {
        char other_error[256] = {0};
        assert(latc_tbset_apply(argv[6], source, &original, true,
                               &ac[0], &ac[1], &ac[2], digest, error, sizeof(error)));
        assert(latc_tbset_apply(argv[6], source, &loaded, true,
                               &bc[0], &bc[1], &bc[2], digest,
                               other_error, sizeof(other_error)));
        assert(!strcmp(error, other_error));
        compare_cfg(&original, &loaded);
    }
    cfg_program_destroy(&original);
    cfg_program_destroy(&loaded);
    return 0;
}
