#include "lat-file-digest.h"
#include "lat-native-image.h"
#include "lat-eflags-link.h"
#include "lat-aot-v2.h"
#include "lat-translation-config.h"
#include "module-pack.h"
#include "native-image.h"
#include "config-host.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const uint32_t indirect_dispatch[] = {
    0x004542ab, 0x0015aeab, 0x00cf016b, 0x002dd96b,
    0x28c0016c, 0x5c000d95, 0x28c0216b, 0x4c000160,
    0x28c543ed, 0x580075a0, 0x004542ae, 0x0015baae,
    0x00cf01ce, 0x004119ce, 0x0010b5ce, 0x28c001cc,
    0x5c005995, 0x28c061cc, 0x58005180, 0x28c0018b,
    0x28c081cc, 0x5c00458b, 0x28c041cc, 0x28c563eb,
    0x5800318b, 0x28c0a1cd, 0x28c0c1cb, 0x58002160,
    0x001502cf, 0x02ffe1ad, 0x02ffe1ef, 0x28c001b0,
    0x29c001f0, 0x02fffd6b, 0x5fffed60, 0x29c563ec,
    0x28c021cb, 0x4c000160,
};

static const uint32_t aot_v2_indirect_dispatch[2][27] = {
    {
        0x004542ab, 0x0015aeab, 0x00cf016b, 0x002dd96b,
        0x28c0016c, 0x5c000d95, 0x28c0216b, 0x4c000160,
        0x28c543ed, 0x580049a0, 0x004542ae, 0x0015baae,
        0x00cf01ce, 0x004119ce, 0x0010b5ce, 0x28c001cc,
        0x5c002d95, 0x28c061cc, 0x58002580, 0x28c0018b,
        0x28c081cc, 0x5c00198b, 0x28c041cc, 0x28c563eb,
        0x5c000d8b, 0x28c021cb, 0x4c000160,
    },
    {
        0x004542ab, 0x0015aeab, 0x00cf016b, 0x002dd96b,
        0x28c0016d, 0x5c000db5, 0x28c0216b, 0x4c000160,
        0x28c543ee, 0x580049c0, 0x004542af, 0x0015beaf,
        0x00cf01ef, 0x004119ef, 0x0010b9ef, 0x28c001ed,
        0x5c002db5, 0x28c061ed, 0x580025a0, 0x28c001ab,
        0x28c081ed, 0x5c0019ab, 0x28c041ed, 0x28c563eb,
        0x5c000dab, 0x28c021eb, 0x4c000160,
    },
};

static bool has_runtime_got_target(const char *assembly, const char *symbol)
{
#ifdef CONFIG_LOONGARCH_NEW_WORLD
    char *needle = g_strdup_printf("%%got_pc_hi20(%s)", symbol);
#else
    char *needle = g_strdup_printf("la.got $t0,%s\n", symbol);
#endif
    bool found = strstr(assembly, needle) != NULL;
    g_free(needle);
    return found;
}

static int test_indirect_register_renaming(void)
{
    for (unsigned int variant = 0; variant < 2; variant++) {
        uint32_t window[28] = {0};
        memcpy(window, aot_v2_indirect_dispatch[variant],
               sizeof(aot_v2_indirect_dispatch[variant]));
        window[27] = 0x29c001f0u;
        if (lat_native_indirect_exit_words(window, sizeof(window)) != 27 ||
            lat_native_indirect_exit_words(window, 107) != 0) {
            fprintf(stderr, "current indirect window rejected\n");
            return -1;
        }
        window[24] ^= 1u;
        if (lat_native_indirect_exit_words(window, sizeof(window))) {
            fprintf(stderr, "modified current indirect window accepted\n");
            return -1;
        }
    }
    if (lat_native_indirect_exit_words(indirect_dispatch,
                                      sizeof(indirect_dispatch)) != 38) {
        fprintf(stderr, "legacy indirect window rejected\n");
        return -1;
    }
    static const uint8_t register_fields[LAT_NATIVE_INDIRECT_EXIT_WORDS] = {
        2, 3, 2, 3, 2, 2, 2, 2, 2, 2, 2, 3, 2, 2, 3, 2, 2, 2, 2,
        2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    };
    static const uint8_t renamed_scratch[] = {13, 14, 15, 16, 1};
    uint32_t renamed[LAT_NATIVE_INDIRECT_EXIT_WORDS];
    memcpy(renamed, indirect_dispatch, sizeof(renamed));

    for (unsigned int i = 0; i < LAT_NATIVE_INDIRECT_EXIT_WORDS; i++) {
        for (unsigned int field = 0; field < register_fields[i]; field++) {
            unsigned int shift = field * 5;
            unsigned int reg = (renamed[i] >> shift) & 31;
            if (reg >= 12 && reg <= 16) {
                renamed[i] &= ~(31u << shift);
                renamed[i] |= (uint32_t)renamed_scratch[reg - 12] << shift;
            }
        }
    }
    if (!lat_native_indirect_exit_valid(renamed)) {
        fprintf(stderr, "renamed indirect dispatch rejected\n");
        return -1;
    }
    renamed[17] ^= 1u;
    if (lat_native_indirect_exit_valid(renamed)) {
        fprintf(stderr, "inconsistent indirect register accepted\n");
        return -1;
    }
    return 0;
}

static int write_fixture(const char *path, int overlap, int incomplete_map,
                         int missing_target, int exit_variant)
{
    unsigned char image[1024] = {0};
    LatNativeImageHeaderV2 *header = (void *)image;
    memcpy(header->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    header->version = LAT_NATIVE_IMAGE_VERSION;
    header->header_size = sizeof(*header);
    header->flags = LAT_NATIVE_IMAGE_X86_STATIC_EXEC |
        (missing_target ? LAT_NATIVE_IMAGE_CROSS_MODULE_TARGETS : 0);
    header->guest_entry = 0x401000;
    header->preferred_guest_base = 0x400000;
    header->guest_image_offset = sizeof(*header);
    header->guest_image_size = 1;
    header->code_offset = header->guest_image_offset + 8;
    header->code_size = missing_target ? 24 : 28;
    header->tb_table_offset = header->code_offset + header->code_size;
    header->tb_count = missing_target ? 1 : 2;
    header->relocation_offset = header->tb_table_offset +
                                header->tb_count * sizeof(LatNativeTbV1);
    header->relocation_count = 3;
    header->pc_map_offset = header->relocation_offset +
                            3 * sizeof(LatNativeRelocationV1);
    header->pc_map_count = missing_target ? 1 : 2;
    strcpy(header->lat_build_id, "aot-v2-module-pack-test-v1");

    uint32_t *code = (void *)(image + header->code_offset);
    code[0] = 0x1e00000c; /* pcaddu18i $t0, 0 */
    code[1] = 0x4c000184; /* jirl $a0, $t0, 0 */
    if (exit_variant == 1) {
        code[1] = 0x4c000181; /* jirl $ra, $t0, 0 */
    }
    code[2] = 0x1e00000c; /* pcaddu18i $t0, 0 */
    code[3] = 0x4c000180; /* jirl $zero, $t0, 0 */
    code[4] = 0x50000000; /* b 0 */
    code[5] = 0x03400000; /* reserved nop */
    code[6] = 0x03400000; /* target TB */

    LatNativeTbV1 *tbs = (void *)(image + header->tb_table_offset);
    tbs[0] = (LatNativeTbV1){
        .guest_pc = 0x401000, .code_offset = 0, .code_size = 24,
        .flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL,
    };
    if (!missing_target) {
        tbs[1] = (LatNativeTbV1){
            .guest_pc = 0x402000,
            .code_offset = overlap ? 20 : 24,
            .code_size = overlap ? 8 : 4,
            .flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL,
        };
    }

    LatNativeRelocationV1 *relocations =
        (void *)(image + header->relocation_offset);
    relocations[0] = (LatNativeRelocationV1){
        .code_offset = 0,
        .addend = 0x402000,
        .kind = LAT_NATIVE_RELOC_TB_TARGET,
        .slots = 2,
        .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0,
    };
    if (exit_variant == 2) {
        relocations[0].reserved = LAT_NATIVE_SYMBOL_EPILOGUE_RET_ID_0;
    } else if (exit_variant == 3) {
        relocations[0].reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1;
    }
    relocations[1] = (LatNativeRelocationV1){
        .code_offset = 8,
        .addend = 0x402000,
        .kind = LAT_NATIVE_RELOC_TB_TARGET,
        .slots = 2,
        .reserved = LAT_NATIVE_SYMBOL_EPILOGUE_RET_ID_0,
    };
    relocations[2] = (LatNativeRelocationV1){
        .code_offset = 16,
        .addend = 0x402000,
        .kind = LAT_NATIVE_RELOC_TB_TARGET,
        .slots = 2,
        .reserved = LAT_NATIVE_SYMBOL_EPILOGUE_RET_ID_0,
    };

    LatNativePcMapV2 *maps = (void *)(image + header->pc_map_offset);
    maps[0] = (LatNativePcMapV2){
        .guest_pc = 0x401000,
        .host_offset_begin = 0,
        .host_offset_end = incomplete_map ? 20 : 24,
        .state_record_offset = (uint32_t)(int32_t)-8,
        .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE |
                 LAT_NATIVE_PC_MAP_STACK_POINTER_DELTA,
    };
    if (!missing_target) {
        maps[1] = (LatNativePcMapV2){
            .guest_pc = 0x402000,
            .host_offset_begin = 24,
            .host_offset_end = 28,
            .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
        };
    }

    size_t size = header->pc_map_offset +
                  header->pc_map_count * sizeof(LatNativePcMapV2);
    FILE *file = fopen(path, "wb");
    if (!file) {
        return -1;
    }
    int result = fwrite(image, size, 1, file) == 1 ? 0 : -1;
    if (fclose(file)) {
        result = -1;
    }
    if (result) {
        return -1;
    }
    return 0;
}

static int test_pc_map_compact_fallback(const char *directory)
{
    g_autofree char *image_path = g_build_filename(
        directory, "pc-map-outlier.native", NULL);
    g_autofree char *maps_path = g_build_filename(
        directory, "pc-maps.bin", NULL);
    g_autofree char *metadata_path = g_build_filename(
        directory, "module.c", NULL);
    gchar *image = NULL;
    gchar *maps = NULL;
    gchar *metadata = NULL;
    gsize image_size = 0;
    gsize maps_size = 0;
    char error[256] = {0};
    int failed = write_fixture(image_path, 0, 0, 0, 0) ||
        !g_file_get_contents(image_path, &image, &image_size, NULL);
    if (!failed) {
        LatNativeImageHeaderV2 *header = (void *)image;
        LatNativePcMapV2 *native_maps =
            (void *)(image + header->pc_map_offset);
        native_maps[0].state_record_offset = 40000;
        native_maps[0].flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE |
            LAT_NATIVE_PC_MAP_STACK_POINTER_DELTA;
        failed = !g_file_set_contents(image_path, image, image_size, NULL) ||
            lat_aot_v2_emit_module_sources(
                image_path, directory, error, sizeof(error));
    }
    if (!failed) {
        failed = !g_file_get_contents(maps_path, &maps, &maps_size, NULL) ||
            !g_file_get_contents(metadata_path, &metadata, NULL, NULL) ||
            maps_size != 2 * sizeof(LatAotPcMapV2) ||
            strstr(metadata, "LAT_AOT_MODULE_COMPACT_PC_MAP") ||
            ((const LatAotPcMapV2 *)maps)[0].state_record_offset != 40000 ||
            ((const LatAotPcMapV2 *)maps)[0].flags !=
                (LAT_AOT_PC_MAP_DYNAMIC_STATE |
                 LAT_AOT_PC_MAP_STACK_POINTER_DELTA);
    }
    if (failed) {
        fprintf(stderr, "PC map compact fallback failed: %s\n",
                error[0] ? error : "invalid output");
    }
    g_free(metadata);
    metadata = NULL;
    g_free(maps);
    g_free(image);
    g_remove(image_path);
    return failed ? -1 : 0;
}

static int test_tb_compact_fallback(const char *directory)
{
    g_autofree char *image_path = g_build_filename(
        directory, "tb-outlier.native", NULL);
    g_autofree char *tbs_path = g_build_filename(
        directory, "tbs.bin", NULL);
    g_autofree char *metadata_path = g_build_filename(
        directory, "module.c", NULL);
    const uint32_t code_size = UINT16_MAX + 1u;
    const size_t guest_size = 8;
    const size_t code_offset = sizeof(LatNativeImageHeaderV2) + guest_size;
    const size_t tb_offset = code_offset + code_size;
    const size_t map_offset = tb_offset + sizeof(LatNativeTbV1);
    const size_t image_size = map_offset + sizeof(LatNativePcMapV2);
    unsigned char *image = g_malloc0(image_size);
    LatNativeImageHeaderV2 *header = (void *)image;
    memcpy(header->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    header->version = LAT_NATIVE_IMAGE_VERSION;
    header->header_size = sizeof(*header);
    header->flags = LAT_NATIVE_IMAGE_X86_STATIC_EXEC;
    header->guest_entry = 0x401000;
    header->preferred_guest_base = 0x400000;
    header->guest_image_offset = sizeof(*header);
    header->guest_image_size = guest_size;
    header->code_offset = code_offset;
    header->code_size = code_size;
    header->tb_table_offset = tb_offset;
    header->tb_count = 1;
    header->relocation_offset = map_offset;
    header->relocation_count = 0;
    header->pc_map_offset = map_offset;
    header->pc_map_count = 1;
    header->tu_table_offset = image_size;
    header->tu_count = 0;
    strcpy(header->lat_build_id, "aot-v2-tb-compact-test-v1");
    ((LatNativeTbV1 *)(image + tb_offset))[0] = (LatNativeTbV1) {
        .guest_pc = 0x401000,
        .code_size = code_size,
        .flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL,
    };
    ((LatNativePcMapV2 *)(image + map_offset))[0] = (LatNativePcMapV2) {
        .guest_pc = 0x401000,
        .host_offset_end = code_size,
        .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
    };
    char error[256] = {0};
    gchar *tbs = NULL;
    gchar *metadata = NULL;
    gsize tbs_size = 0;
    int failed = !g_file_set_contents(image_path, (const char *)image,
                                      image_size, NULL) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error)) ||
        !g_file_get_contents(tbs_path, &tbs, &tbs_size, NULL) ||
        !g_file_get_contents(metadata_path, &metadata, NULL, NULL) ||
        tbs_size != sizeof(LatAotTbV2) ||
        strstr(metadata, "LAT_AOT_MODULE_COMPACT_TB_TABLE") ||
        ((const LatAotTbV2 *)tbs)[0].host_size != code_size;
    if (failed) {
        fprintf(stderr, "TB compact fallback failed: %s\n",
                error[0] ? error : "invalid output");
    }
    g_free(metadata);
    g_free(tbs);
    g_free(image);
    g_remove(image_path);
    return failed ? -1 : 0;
}

static int test_unrelated_physical_target(const char *directory)
{
    char *path = g_build_filename(directory, "unrelated-physical.native", NULL);
    char *text_path = g_build_filename(directory, "text.bin", NULL);
    char error[256] = {0};
    gchar *image = NULL, *expected = NULL, *actual = NULL;
    gsize image_size = 0, expected_size = 0, actual_size = 0;
    int failed = 0;
    for (unsigned test = 0; test < 3 && !failed; test++) {
        failed = write_fixture(path, 0, 0, test == 0, 0) ||
            !g_file_get_contents(path, &image, &image_size, NULL);
        if (failed) break;
        LatNativeImageHeaderV2 *header = (void *)image;
        LatNativeTbV1 *tbs = (void *)(image + header->tb_table_offset);
        LatNativeRelocationV1 *rel = (void *)(image + header->relocation_offset);
        if (test == 1) {
            header->flags |= LAT_NATIVE_IMAGE_CROSS_MODULE_TARGETS;
            tbs[0].guest_pc = rel[0].addend;
            tbs[0].flags = LAT_AOT_TB_CODE64;
            tbs[1].flags = LAT_AOT_TB_PARALLEL;
        }
        failed = !g_file_set_contents(path, image, image_size, NULL) ||
            lat_aot_v2_emit_module_sources(path, directory, error, sizeof(error)) ||
            !g_file_get_contents(text_path, &expected, &expected_size, NULL);
        /* Ignore unrelated addresses, mismatched flags, and irrelevant hints. */
        rel[0].physical_target_plus_one = test == 2 ? 2 : 1;
        failed = failed || !g_file_set_contents(path, image, image_size, NULL) ||
            lat_aot_v2_emit_module_sources(path, directory, error, sizeof(error)) ||
            !g_file_get_contents(text_path, &actual, &actual_size, NULL) ||
            actual_size != expected_size ||
            memcmp(actual, expected, expected_size);
        g_clear_pointer(&actual, g_free);
        g_clear_pointer(&expected, g_free);
        g_clear_pointer(&image, g_free);
    }
    if (failed) {
        fprintf(stderr, "unrelated physical target changed logical exit: %s\n", error);
    }
    g_free(actual);
    g_free(expected);
    g_free(image);
    g_free(text_path);
    g_free(path);
    return failed ? -1 : 0;
}

static int test_primary_tb_aliases(const char *directory)
{
    unsigned char image[1024] = {0};
    LatNativeImageHeaderV2 *header = (void *)image;
    memcpy(header->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    header->version = LAT_NATIVE_IMAGE_VERSION;
    header->header_size = sizeof(*header);
    header->flags = LAT_NATIVE_IMAGE_NO_PRECISE_SIGNAL_MAP;
    header->guest_entry = 0x401000;
    header->preferred_guest_base = 0x400000;
    header->guest_image_offset = sizeof(*header);
    header->guest_image_size = 1;
    header->code_offset = header->guest_image_offset + 8;
    header->code_size = 24;
    header->tb_table_offset = header->code_offset + header->code_size;
    header->tb_count = 3;
    header->relocation_offset = header->tb_table_offset +
                                3 * sizeof(LatNativeTbV1);
    header->relocation_count = 1;
    header->pc_map_offset = header->relocation_offset +
                            sizeof(LatNativeRelocationV1);
    header->pc_map_count = 3;
    header->tu_table_offset = header->pc_map_offset +
                              3 * sizeof(LatNativePcMapV2);
    header->tu_count = 1;
    strcpy(header->lat_build_id, "aot-v2-primary-alias-test");

    uint32_t *code = (void *)(image + header->code_offset);
    code[0] = 0x03400000;
    code[1] = 0x03400000;
    code[2] = 0x1e00000c;
    code[3] = 0x4c000184;
    code[4] = 0x03400000;
    code[5] = 0x03400000;

    LatNativeTbV1 *tbs = (void *)(image + header->tb_table_offset);
    tbs[0] = (LatNativeTbV1){
        .guest_pc = 0x401000, .code_offset = 0, .code_size = 8,
        .flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL,
    };
    tbs[1] = (LatNativeTbV1){
        .guest_pc = 0x401000, .code_offset = 8, .code_size = 8,
        .flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL,
    };
    tbs[2] = (LatNativeTbV1){
        .guest_pc = 0x402000, .code_offset = 16, .code_size = 8,
        .flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL,
    };

    LatNativeRelocationV1 *relocation =
        (void *)(image + header->relocation_offset);
    *relocation = (LatNativeRelocationV1){
        .code_offset = 8,
        .addend = 0x402000,
        .kind = LAT_NATIVE_RELOC_TB_TARGET,
        .slots = 2,
        .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0,
    };

    LatNativePcMapV2 *maps = (void *)(image + header->pc_map_offset);
    maps[0] = (LatNativePcMapV2){
        .guest_pc = 0x401000, .host_offset_begin = 0,
        .host_offset_end = 8, .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
    };
    maps[1] = (LatNativePcMapV2){
        .guest_pc = 0x401000, .host_offset_begin = 8,
        .host_offset_end = 16, .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
    };
    maps[2] = (LatNativePcMapV2){
        .guest_pc = 0x402000, .host_offset_begin = 16,
        .host_offset_end = 24, .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
    };
    LatNativeTuV1 *tu = (void *)(image + header->tu_table_offset);
    *tu = (LatNativeTuV1){
        .code_offset = 0, .code_size = header->code_size,
        .search_offset = header->code_size,
    };

    size_t size = header->tu_table_offset + sizeof(*tu);
    char *image_path = g_build_filename(directory, "primary-alias.native", NULL);
    char *text_path = g_build_filename(directory, "text.bin", NULL);
    char *tbs_path = g_build_filename(directory, "tbs.bin", NULL);
    char error[256] = {0};
    gchar *text = NULL;
    gchar *tb_data = NULL;
    gsize text_size = 0;
    gsize tb_size = 0;
    int failed = !g_file_set_contents(image_path, (const char *)image,
                                      size, NULL) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error)) ||
        !g_file_get_contents(text_path, &text, &text_size, NULL) ||
        !g_file_get_contents(tbs_path, &tb_data, &tb_size, NULL);
    const LatAotTbCompactV1 *output_tbs = (const void *)tb_data;
    const uint32_t *words = (const void *)text;
    if (!failed) {
        failed = text_size != header->code_size ||
            tb_size != 2 * sizeof(*output_tbs) ||
            output_tbs[0].guest_rva != 0x1000 ||
            output_tbs[0].host_offset != 0 ||
            output_tbs[1].guest_rva != 0x2000 ||
            output_tbs[1].host_offset != 16 ||
            words[2] != 0x50000800 ||
            words[3] != 0x03400000;
    }
    if (failed) {
        fprintf(stderr, "physical TB alias was not packed: %s\n",
                error[0] ? error : "invalid output");
    }
    g_free(tb_data);
    g_free(text);
    g_free(tbs_path);
    g_free(text_path);
    g_free(image_path);
    return failed ? -1 : 0;
}

static int test_conditional_exits(const char *directory)
{
    const struct {
        int displacement;
        unsigned effects, target_flags;
        int missing, no_hint, interior, threaded;
    } cases[] = {
        {32, 0, 3, 0, 0, 0, 1}, {-32, 0, 3, 0, 0, 0, 1},
        {131068, 0, 3, 0, 0, 0, 1}, {-131072, 0, 3, 0, 0, 0, 1},
        {131072, 0, 3, 0, 0, 0, 0}, {-131076, 0, 3, 0, 0, 0, 0},
        {32, 1, 3, 0, 0, 0, 0}, {32, 2, 3, 0, 0, 0, 1},
        {32, 0, 1, 0, 0, 0, 0}, {32, 0, 3, 1, 0, 0, 0},
        {32, 0, 3, 0, 1, 0, 0}, {32, 0, 3, 0, 0, 1, 0},
    };
    char *path = g_build_filename(directory, "conditional.native", NULL);
    char *text_path = g_build_filename(directory, "text.bin", NULL);
    for (unsigned test = 0; test < G_N_ELEMENTS(cases); test++) {
        uint64_t source = cases[test].displacement < 0 ?
                          -cases[test].displacement : 0;
        uint64_t target = cases[test].displacement > 0 ?
                          cases[test].displacement : 0;
        uint64_t code_size = MAX(source + 24, target + 8);
        size_t image_size = sizeof(LatNativeImageHeaderV2) + 8 + code_size +
            2 * sizeof(LatNativeTbV1) + sizeof(LatNativeRelocationV1) +
            2 * sizeof(LatNativePcMapV2);
        uint8_t *image = g_malloc0(image_size);
        LatNativeImageHeaderV2 *h = (void *)image;
        memcpy(h->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
        h->version = LAT_NATIVE_IMAGE_VERSION;
        h->header_size = sizeof(*h);
        h->flags = LAT_NATIVE_IMAGE_X86_STATIC_EXEC |
                   LAT_NATIVE_IMAGE_CROSS_MODULE_TARGETS;
        h->guest_image_offset = sizeof(*h);
        h->guest_image_size = 8;
        h->code_offset = sizeof(*h) + 8;
        h->code_size = code_size;
        h->tb_table_offset = h->code_offset + code_size;
        h->tb_count = cases[test].missing ? 1 : 2;
        h->relocation_offset = h->tb_table_offset +
                              h->tb_count * sizeof(LatNativeTbV1);
        h->relocation_count = cases[test].interior ? 0 : 1;
        h->pc_map_offset = h->relocation_offset +
                          h->relocation_count * sizeof(LatNativeRelocationV1);
        h->pc_map_count = h->tb_count;
        strcpy(h->lat_build_id, "conditional-exit-test");
        uint32_t *code = (void *)(image + h->code_offset + source);
        uint32_t original = ((0x16u + test % 6) << 26) | (2u << 10) | 0x18du;
        code[0] = original;
        code[1] = 0x50000000u;
        code[2] = cases[test].effects ? 0x003f358au : 0x03400000u;
        code[3] = 0x03400000u;
        code[4] = 0x1e00000cu;
        code[5] = 0x4c000184u;
        if (cases[test].interior) {
            code[4] = 0x50000000u | ((target + 4 - source - 16) / 4) << 10;
            code[5] = 0x03400000u;
        }
        LatNativeTbV1 *tbs = (void *)(image + h->tb_table_offset);
        tbs[0] = (LatNativeTbV1){
            .guest_pc = 0x1000, .code_offset = source, .code_size = 24,
            .flags = 3, .conditional_exit_offset = cases[test].no_hint ? 0 : 1,
        };
        if (!cases[test].missing) {
            tbs[1] = (LatNativeTbV1){
                .guest_pc = 0x2000, .code_offset = target, .code_size = 8,
                .flags = cases[test].target_flags,
                .optimization_flags = LAT_NATIVE_TB_ENTRY_FLAGS_DEAD,
            };
        }
        if (cases[test].effects == 2) {
            tbs[0].eflags_offset[1] = 9;
            tbs[0].eflags_instruction = code[2];
        }
        LatNativeRelocationV1 *rel = (void *)(image + h->relocation_offset);
        if (h->relocation_count) {
            *rel = (LatNativeRelocationV1){
                .code_offset = source + 16, .addend = 0x2000,
                .kind = LAT_NATIVE_RELOC_TB_TARGET, .slots = 2,
                .target = cases[test].target_flags,
                .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1,
            };
        }
        LatNativePcMapV2 *maps = (void *)(image + h->pc_map_offset);
        unsigned source_map = source && !cases[test].missing ? 1 : 0;
        maps[source_map] = (LatNativePcMapV2){
            .guest_pc = 0x1000, .host_offset_begin = source,
            .host_offset_end = source + 24, .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
        };
        if (!cases[test].missing) {
            maps[!source_map] = (LatNativePcMapV2){
                .guest_pc = 0x2000, .host_offset_begin = target,
                .host_offset_end = target + 8, .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
            };
        }
        image_size = h->pc_map_offset + h->pc_map_count * sizeof(*maps);
        char error[256] = {0};
        gchar *text = NULL;
        gsize size = 0;
        int failed = !g_file_set_contents(path, (const char *)image, image_size, NULL) ||
            lat_aot_v2_emit_module_sources(path, directory, error, sizeof(error)) ||
            !g_file_get_contents(text_path, &text, &size, NULL);
        uint32_t expected = cases[test].threaded ?
            (original & 0xfc0003ffu) |
            (((uint32_t)(cases[test].displacement / 4) & 0xffffu) << 10) : original;
        uint32_t actual = 0;
        if (!failed && size >= source + 4) {
            memcpy(&actual, text + source, 4);
        }
        g_free(text);
        g_free(image);
        if (failed || actual != expected) {
            fprintf(stderr, "conditional exit case %u failed: %s (%08x != %08x)\n",
                    test, error, actual, expected);
            g_free(path);
            g_free(text_path);
            return -1;
        }
    }
    g_free(path);
    g_free(text_path);
    return 0;
}

static void test_conditional_fallthrough(const char *directory)
{
    enum {
        INCOMING = 0, SOURCE = 16, FALL = 48, NEXT = 80, SINK = 112, TAKEN = 128,
        NEW_SOURCE = 40, PAIR_SOURCE = 64, PAIR_FALL = 72, SECOND_STUB = 28,
    };
    const uint32_t nop = 0x03400000u;
    const uint32_t flags = 0x003f358au; /* x86sub.w */
    const uint32_t jump = 0x50000000u;
    const uint32_t ret = 0x4c000020u;
    g_autofree char *path = g_build_filename(directory, "fallthrough.native", NULL);
    g_autofree char *text_path = g_build_filename(directory, "text.bin", NULL);
    g_autofree char *maps_path = g_build_filename(directory, "pc-maps.bin", NULL);
    g_autofree char *tbs_path = g_build_filename(directory, "tbs.bin", NULL);
    const uint32_t conditions[] = {
        0x5800118du, 0x5800118du, 0x5800118du, 0x5800118du,
        0x40001180u, 0x44001180u,
        0x48001060u, 0x48001160u,
        0x5800118du, 0x5800118du,
        0x48001060u, 0x48001160u,
        0x5800118du,
    };
    uint64_t moved_fallback = 0;
    for (unsigned i = 0; i < G_N_ELEMENTS(conditions); i++) {
        const uint32_t condition = conditions[i];
        const bool thread_wide = i == 10;
        const bool taken_dead = i == 1 || thread_wide;
        const bool has_local_address = i == 2 || (i >= 9 && i <= 11);
        const bool missing_taken = i == 8 || i == 9;
        const bool triple = i == 12;
        const bool chained = i == 3 || triple;
        uint32_t code[] = {
            jump, nop, has_local_address ? 0x1800000cu : nop, 0,
            nop, condition, flags, jump, nop, flags, jump, nop,
            ret, 0, 0, 0, 0, 0, 0, 0,
            ret, 0, 0, 0, 0, 0, 0, 0,
            ret, 0, 0, 0, ret, 0,
        };
        if (chained) {
            memcpy((char *)code + FALL, (const char *)code + SOURCE, 32);
        }
        if (triple) {
            memcpy((char *)code + NEXT, (const char *)code + SOURCE, 32);
        }
        LatNativeTbV1 tbs[] = {
            {.guest_pc = 0x1000, .code_offset = INCOMING, .code_size = 12, .flags = 3},
            {.guest_pc = 0x2000, .code_offset = SOURCE, .code_size = 32, .flags = 3,
             .eflags_offset = {9, 21}, .eflags_instruction = flags,
             .conditional_exit_offset = 5, .tu_index = 1},
            {.guest_pc = 0x2004, .code_offset = FALL,
             .code_size = chained ? 32 : 4, .flags = 3,
             .conditional_exit_offset = chained ? 5 : 0,
             .eflags_offset = {chained ? 9 : 0, chained ? 21 : 0},
             .eflags_instruction = chained ? flags : 0,
             .optimization_flags = LAT_NATIVE_TB_ENTRY_FLAGS_DEAD, .tu_index = 2},
            {.guest_pc = 0x2008, .code_offset = NEXT, .code_size = triple ? 32 : 4,
             .flags = 3, .conditional_exit_offset = triple ? 5 : 0,
             .eflags_offset = {triple ? 9 : 0, triple ? 21 : 0},
             .eflags_instruction = triple ? flags : 0,
             .optimization_flags = LAT_NATIVE_TB_ENTRY_FLAGS_DEAD, .tu_index = 3},
            {.guest_pc = 0x200c, .code_offset = SINK, .code_size = 4, .flags = 3,
             .optimization_flags = LAT_NATIVE_TB_ENTRY_FLAGS_DEAD, .tu_index = 4},
            {.guest_pc = 0x3000, .code_offset = TAKEN, .code_size = 4, .flags = 3,
             .optimization_flags = taken_dead ? LAT_NATIVE_TB_ENTRY_FLAGS_DEAD : 0,
             .tu_index = 5},
        };
        LatNativeRelocationV1 rels[] = {
            {.code_offset = INCOMING, .addend = 0x2000},
            {.code_offset = SOURCE + 12, .addend = 0x2004,
             .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0},
            {.code_offset = SOURCE + 24, .addend = missing_taken ? 0x4000 : 0x3000,
             .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1},
            {.code_offset = FALL + 12, .addend = 0x2008,
             .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0},
            {.code_offset = FALL + 24, .addend = 0x2000,
             .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1},
            {.code_offset = NEXT + 12, .addend = 0x200c,
             .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0},
            {.code_offset = NEXT + 24, .addend = 0x3000,
             .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1},
        };
        size_t relocation_count = triple ? G_N_ELEMENTS(rels) : (chained ? 5 : 3);
        LatNativeTuV1 tus[G_N_ELEMENTS(tbs)] = {0};
        LatNativePcMapV2 maps[G_N_ELEMENTS(tbs)] = {0};
        for (size_t j = 0; j < relocation_count; j++) {
            rels[j].target = 3;
            rels[j].kind = LAT_NATIVE_RELOC_TB_TARGET;
            rels[j].slots = 2;
        }
        for (unsigned j = 0; j < G_N_ELEMENTS(tbs); j++) {
            tus[j].code_offset = tbs[j].code_offset;
            tus[j].code_size = tbs[j].code_size;
            tus[j].search_offset = tus[j].code_offset + tus[j].code_size;
            maps[j] = (LatNativePcMapV2) {
                .guest_pc = tbs[j].guest_pc,
                .host_offset_begin = tus[j].code_offset,
                .host_offset_end = tus[j].search_offset,
                .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
            };
        }
        maps[1].flags |= LAT_NATIVE_PC_MAP_STACK_POINTER_DELTA;
        maps[1].state_record_offset = (uint32_t)-8;
        if (chained) {
            maps[2].flags |= LAT_NATIVE_PC_MAP_STACK_POINTER_DELTA;
            maps[2].state_record_offset = (uint32_t)-16;
        }

        if (triple) {
            maps[3].flags |= LAT_NATIVE_PC_MAP_STACK_POINTER_DELTA;
            maps[3].state_record_offset = (uint32_t)-24;
        }
        LatNativeImageHeaderV2 h = {
            .magic = LAT_NATIVE_IMAGE_MAGIC, .version = LAT_NATIVE_IMAGE_VERSION,
            .header_size = sizeof(h),
            .flags = LAT_NATIVE_IMAGE_X86_STATIC_EXEC |
                     (missing_taken ? LAT_NATIVE_IMAGE_CROSS_MODULE_TARGETS : 0),
            .guest_image_offset = sizeof(h), .guest_image_size = 8,
            .code_offset = sizeof(h) + 8, .code_size = sizeof(code),
            .tb_count = G_N_ELEMENTS(tbs), .relocation_count = relocation_count,
            .pc_map_count = G_N_ELEMENTS(maps), .tu_count = G_N_ELEMENTS(tus),
            .lat_build_id = "conditional-fallthrough-test",
        };
        h.tb_table_offset = h.code_offset + sizeof(code);
        h.relocation_offset = h.tb_table_offset + sizeof(tbs);
        h.pc_map_offset = h.relocation_offset + relocation_count * sizeof(*rels);
        h.tu_table_offset = h.pc_map_offset + sizeof(maps);
        size_t size = h.tu_table_offset + sizeof(tus);
        g_autofree uint8_t *image = g_malloc0(size);
        memcpy(image, &h, sizeof(h));
        memcpy(image + h.code_offset, code, sizeof(code));
        memcpy(image + h.tb_table_offset, tbs, sizeof(tbs));
        memcpy(image + h.relocation_offset, rels, relocation_count * sizeof(*rels));
        memcpy(image + h.pc_map_offset, maps, sizeof(maps));
        memcpy(image + h.tu_table_offset, tus, sizeof(tus));
        char error[256] = {0};
        g_assert_true(g_file_set_contents(path, (const char *)image, size, NULL));
        int result = lat_aot_v2_emit_module_sources(path, directory, error, sizeof(error));
        if (result) {
            g_error("conditional fallthrough fixture: %s", error);
        }

        g_autofree char *out_text = NULL;
        g_autofree char *out_tbs = NULL;
        g_autofree char *out_maps = NULL;
        gsize out_maps_size, out_tbs_size;
        g_assert_true(g_file_get_contents(text_path, &out_text, NULL, NULL));
        g_assert_true(g_file_get_contents(tbs_path, &out_tbs, &out_tbs_size, NULL));
        g_assert_true(g_file_get_contents(maps_path, &out_maps, &out_maps_size, NULL));
        const uint32_t *words = (const void *)out_text;
        const LatAotTbCompactV1 *entries = (const void *)out_tbs;
        const LatAotPcMapCompactV1 *pc_maps = (const void *)out_maps;
        uint64_t target = 0;
        g_assert_cmpuint(out_tbs_size, ==, G_N_ELEMENTS(tbs) * sizeof(*entries));
        g_assert_true(lat_native_decode_local_branch_target(words, 1, 0, sizeof(code), &target));
        g_assert_cmpuint(entries[1].guest_rva, ==, 0x2000);
        g_assert_cmpuint(entries[1].host_offset, ==, target);
        if (triple) {
            g_assert_cmpuint(target, ==, SINK - 24);
            g_assert_cmpuint(entries[4].host_offset, ==, SINK);
            for (unsigned j = 0; j < 3; j++) {
                uint64_t hot = SINK - 24 + j * 8;
                uint64_t cold = SOURCE + j * 12;
                g_assert_cmpuint(entries[j + 1].host_offset, ==, hot);
                g_assert_cmpuint(entries[j + 1].host_size, ==, 8);
                g_assert_true(lat_native_decode_local_branch_target(
                    words + hot / 4 + 1, 1, hot + 4, sizeof(code), &target));
                g_assert_cmpuint(target, ==, cold);
                g_assert_cmphex(words[cold / 4], ==, flags);
                g_assert_cmpuint(pc_maps[j + 1].host_offset_begin, ==, cold);
                g_assert_cmpuint(pc_maps[j + 4].host_offset_begin, ==, hot);
                g_assert_cmpuint(pc_maps[j + 4].guest_rva, ==, 0x2000 + j * 4);
                g_assert_cmpint(pc_maps[j + 4].stack_pointer_delta, ==, -8 * ((int)j + 1));
            }
            g_assert_cmpuint(out_maps_size, ==, (G_N_ELEMENTS(maps) + 3) * sizeof(*pc_maps));
            g_assert_true(lat_native_decode_local_branch_target(
                words + (SOURCE + 28) / 4, 1, SOURCE + 28, sizeof(code), &target));
            g_assert_cmpuint(target, ==, TAKEN);
            continue;
        }
        if (chained) {
            g_assert_cmpuint(target, ==, PAIR_SOURCE);
            g_assert_cmpuint(entries[1].host_size, ==, PAIR_FALL - PAIR_SOURCE);
            g_assert_cmpuint(entries[2].host_offset, ==, PAIR_FALL);
            g_assert_cmpuint(entries[2].host_size, ==, NEXT - PAIR_FALL);
            g_assert_cmpuint(entries[3].host_offset, ==, NEXT);
            g_assert_cmphex(words[SECOND_STUB / 4], ==, flags);
            uint64_t condition_pc = NEXT - 4;
            g_assert_true(lat_native_decode_local_branch_target(
                words + condition_pc / 4, 1, condition_pc, sizeof(code), &target));
            g_assert_cmpuint(target, ==, SECOND_STUB);
            uint64_t stub_exit = SECOND_STUB + 4;
            g_assert_true(lat_native_decode_local_branch_target(
                words + stub_exit / 4, 1, stub_exit, sizeof(code), &target));
            g_assert_cmpuint(target, ==, PAIR_SOURCE);
            g_assert_cmpuint(out_maps_size, ==, (G_N_ELEMENTS(maps) + 2) * sizeof(*pc_maps));
            g_assert_cmpuint(pc_maps[2].host_offset_begin, ==, SECOND_STUB);
            g_assert_cmpuint(pc_maps[4].host_offset_begin, ==, PAIR_FALL);
            g_assert_cmpuint(pc_maps[2].guest_rva, ==, 0x2004);
            g_assert_cmpuint(pc_maps[4].guest_rva, ==, 0x2004);
            g_assert_cmpint(pc_maps[2].stack_pointer_delta, ==, -16);
            g_assert_cmpint(pc_maps[4].stack_pointer_delta, ==, -16);
            continue;
        }
        g_assert_cmpuint(target, ==, has_local_address ? SOURCE : NEW_SOURCE);
        g_assert_cmpuint(entries[2].host_offset, ==, FALL);
        if (missing_taken) {
            uint64_t taken_jump = has_local_address ? SOURCE + 24 : SOURCE + 4;
            uint64_t fallback = 0;
            g_assert_true(lat_native_decode_local_branch_target(
                words + taken_jump / 4, 1, taken_jump, UINT64_MAX, &fallback));
            g_assert_cmpuint(fallback, >=, sizeof(code));
            if (has_local_address) {
                g_assert_cmpuint(fallback, ==, moved_fallback);
            } else {
                moved_fallback = fallback;
            }
        }
        if (has_local_address) {
            g_assert_cmpuint(out_maps_size, ==, G_N_ELEMENTS(maps) * sizeof(*pc_maps));
            uint64_t site = SOURCE + 4;
            if (thread_wide) {
                g_assert_true(lat_native_decode_local_branch_target(
                    words + site / 4, 1, site, sizeof(code), &target));
                g_assert_cmpuint(target, ==, TAKEN);
                g_assert_cmphex(words[site / 4] & 0xfc0003e0u,
                                ==, condition & 0xfc0003e0u);
            } else {
                g_assert_cmphex(words[site / 4], ==, condition);
            }
            continue;
        }
        g_assert_cmpuint(entries[1].host_size, ==, FALL - NEW_SOURCE);
        g_assert_true(lat_native_decode_local_branch_target(words + (FALL - 4) / 4,
                                                            1, FALL - 4, sizeof(code), &target));
        g_assert_cmpuint(target, ==, taken_dead ? TAKEN : SOURCE);
        g_assert_cmphex(words[SOURCE / 4], ==, taken_dead ? nop : flags);
        g_assert_cmphex(words[FALL / 4], ==, ret);
        g_assert_cmpuint(out_maps_size, ==, (G_N_ELEMENTS(maps) + 1) * sizeof(*pc_maps));
        g_assert_cmpuint(pc_maps[1].host_offset_begin, ==, SOURCE);
        g_assert_cmpuint(pc_maps[1].host_size, ==, 12);
        g_assert_cmpuint(pc_maps[2].host_offset_begin, ==, NEW_SOURCE);
        g_assert_cmpuint(pc_maps[2].host_size, ==, 8);
        g_assert_cmpuint(pc_maps[1].guest_rva, ==, 0x2000);
        g_assert_cmpuint(pc_maps[2].guest_rva, ==, 0x2000);
        g_assert_cmpint(pc_maps[1].stack_pointer_delta, ==, -8);
        g_assert_cmpint(pc_maps[2].stack_pointer_delta, ==, -8);
    }
    g_remove(path);
}

static int test_indirect_exits(const char *directory)
{
    if (test_indirect_register_renaming()) {
        return -1;
    }
    char *path = g_build_filename(directory, "fixture.native", NULL);
    char *assembly_path = g_build_filename(directory, "module.S", NULL);
    char *text_path = g_build_filename(directory, "text.bin", NULL);
    char *slots_path = g_build_filename(directory, "guest-slots.bin", NULL);
    for (unsigned int test = 0; test < 12; test++) {
        unsigned char image[1024] = {0};
        LatNativeImageHeaderV2 *h = (void *)image;
        memcpy(h->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
        h->version = LAT_NATIVE_IMAGE_VERSION;
        h->header_size = sizeof(*h);
        h->flags = LAT_NATIVE_IMAGE_X86_STATIC_EXEC |
                   (test == 1 ? LAT_NATIVE_IMAGE_PIE : 0);
        uint64_t source_pc = test == 7 ? 0x400800 :
                             test == 8 ? 0x80001000 : 0x401000;
        uint64_t target_pc = test == 8 ? 0x80002000 : 0x402000;
        h->guest_entry = source_pc;
        h->preferred_guest_base = test == 7 ? 0x400123 :
                                  test == 8 ? 0x80000000 : 0x400000;
        h->guest_image_offset = sizeof(*h);
        h->guest_image_size = 1;
        h->code_offset = sizeof(*h) + 8;
        h->code_size = test == 11 ? 320 : 164;
        h->tb_table_offset = h->code_offset + h->code_size;
        h->tb_count = 2;
        h->relocation_offset = h->tb_table_offset + 2 * sizeof(LatNativeTbV1);
        h->pc_map_offset = h->relocation_offset;
        h->pc_map_count = test == 5 ? 3 : test == 6 ? 1 : 2;
        strcpy(h->lat_build_id, "indirect-dispatch-test");
        memcpy(image + h->code_offset + 4, indirect_dispatch,
               sizeof(indirect_dispatch));
        if (test >= 9) {
            memcpy(image + h->code_offset + 4,
                   aot_v2_indirect_dispatch[test == 11 ? 0 : test - 9],
                   sizeof(aot_v2_indirect_dispatch[0]));
        }
        if (test == 11) {
            memcpy(image + h->code_offset + 164,
                   aot_v2_indirect_dispatch[0],
                   sizeof(aot_v2_indirect_dispatch[0]));
        }
        uint32_t runtime_exit = 0x50000000u;
        memcpy(image + h->code_offset + 156, &runtime_exit, 4);
        LatNativeTbV1 *tbs = (void *)(image + h->tb_table_offset);
        tbs[0] = (LatNativeTbV1){
            .guest_pc = source_pc, .code_size = 160,
            .flags = test == 4 ? 1 : 3,
            .indirect_exit_offset = test == 2 ? 0 : 5,
        };
        tbs[1] = (LatNativeTbV1){
            .guest_pc = test == 11 ? source_pc :
                        test == 3 ? 0x1000000 : target_pc,
            .code_offset = 160, .code_size = test == 11 ? 160 : 4,
            .flags = 3, .indirect_exit_offset = test == 11 ? 5 : 0,
        };
        LatNativePcMapV2 *maps = (void *)(image + h->pc_map_offset);
        maps[0] = (LatNativePcMapV2){
            .guest_pc = source_pc, .host_offset_end = test == 5 ? 80 : 160,
            .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
        };
        if (test == 5) {
            maps[1] = (LatNativePcMapV2){
                .guest_pc = 0x401000, .host_offset_begin = 80,
                .host_offset_end = 160, .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
            };
        }
        if (test != 6) {
            maps[h->pc_map_count - 1] = (LatNativePcMapV2){
                .guest_pc = tbs[1].guest_pc, .host_offset_begin = 160,
                .host_offset_end = h->code_size,
                .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
            };
        }
        size_t size = h->pc_map_offset + h->pc_map_count * sizeof(*maps);
        char error[256] = {0};
        if (test == 0) {
            const uint32_t invalid[] = {2, 9, UINT32_MAX};
            for (unsigned int i = 0; i < G_N_ELEMENTS(invalid); i++) {
                tbs[0].indirect_exit_offset = invalid[i];
                if (!lat_native_image_validate(image, size, error, sizeof(error))) {
                    fprintf(stderr, "bad indirect offset accepted\n");
                    return -1;
                }
            }
            tbs[0].indirect_exit_offset = 5;
            image[h->code_offset + 4] ^= 1;
            if (!lat_native_image_validate(image, size, error, sizeof(error))) {
                fprintf(stderr, "bad indirect template accepted\n");
                return -1;
            }
            image[h->code_offset + 4] ^= 1;
        }
        if (!g_file_set_contents(path, (const char *)image, size, NULL) ||
            lat_aot_v2_emit_module_sources(path, directory, error, sizeof(error))) {
            fprintf(stderr, "indirect case %u failed: %s\n", test, error);
            return -1;
        }
        gchar *assembly = NULL, *text = NULL, *slots = NULL;
        gsize text_size, slots_size;
        int enabled = test == 0 || test == 1 || test == 6 ||
                      test == 7 || test == 8 || test >= 9;
        unsigned base_words = test == 1 || test == 7 ? 2 :
                              test == 8 ? 3 : 1;
        if (!g_file_get_contents(assembly_path, &assembly, NULL, NULL) ||
            !g_file_get_contents(text_path, &text, &text_size, NULL) ||
            !g_file_get_contents(slots_path, &slots, &slots_size, NULL) ||
            !!strstr(assembly, ".Llat_local_targets:\n") != enabled ||
            text_size != h->code_size ||
            (enabled && (!strstr(assembly, "beqz $a7,.Llat_local_miss_") ||
                         !strstr(assembly, "add.d $a7,$a7,$t1\n"
                                           "jr $a7\n") ||
                         !strstr(assembly, "bne $t0,$r21,.Llat_local_end_") ||
                         !strstr(assembly, "la.pcrel $t1,.Llat_local_targets\n") ||
                         !strstr(assembly, test >= 9 ? ".rept 8\n" :
                             base_words == 1 ? ".rept 19\n" :
                             base_words == 2 ? ".rept 18\n" :
                                               ".rept 17\n"))) ||
            (test >= 9 && test < 11 && (!strstr(assembly,
                ".incbin \"text.bin\",112,52\n") ||
                memcmp(text + 112, image + h->code_offset + 112, 52))) ||
            (test == 6 && strstr(assembly, "lat_aot_generated_text_begin+160-"))) {
            fprintf(stderr, "indirect output case %u failed\n", test);
            return -1;
        }
        if (test == 11 &&
            (strstr(assembly, ".Llat_local_miss_1:\n") ||
             strstr(assembly, ".rept 4294967") ||
             !strstr(assembly, ".incbin \"text.bin\",112,208\n") ||
             memcmp(text + 160, image + h->code_offset + 160, 160))) {
            fprintf(stderr, "non-primary indirect exit was dispatched\n");
            return -1;
        }
        if (test == 1) {
            const LatAotGuestSlotV2 *slot = (const void *)slots;
            uint32_t load;
            memcpy(&load, text + 4, 4);
            if (slots_size != sizeof(*slot) || slot->guest_rva != 0x1000 ||
                slot->fp_offset != -8 || load != 0x28ffe2ccu) {
                fprintf(stderr, "PIE indirect base did not use guest slots\n");
                return -1;
            }
        }
        if (enabled) {
            uint64_t local_base = test == 7 ? 0x400123 :
                                  test == 8 ? 0x80001000 : 0x401000;
            uint32_t expected[3] = {
                0x1400000cu |
                    ((uint32_t)(local_base >> 12) & 0xfffff) << 5,
                0x03800000u | ((uint32_t)local_base & 0xfff) << 10 |
                    12u << 5 | 12u,
                0x1600000cu |
                    ((uint32_t)(local_base >> 32) & 0xfffff) << 5,
            };
            if (test == 1) {
                expected[0] = 0x28ffe2ccu;
                expected[1] = 0x28c0018cu;
            }
            gchar *block = base_words == 1 ? g_strdup_printf(
                ".incbin \"text.bin\",0,4\n.word 0x%08x\nsub.d", expected[0]) :
                base_words == 2 ? g_strdup_printf(
                ".incbin \"text.bin\",0,4\n.word 0x%08x\n"
                ".word 0x%08x\nsub.d", expected[0], expected[1]) :
                g_strdup_printf(
                ".incbin \"text.bin\",0,4\n.word 0x%08x\n"
                ".word 0x%08x\n.word 0x%08x\nsub.d",
                expected[0], expected[1], expected[2]);
            if (!strstr(assembly, block)) {
                fprintf(stderr, "indirect base case %u was encoded incorrectly\n",
                        test);
                return -1;
            }
            g_free(block);
        }
        if (!enabled && memcmp(text + 4, indirect_dispatch,
                               sizeof(indirect_dispatch))) {
            fprintf(stderr, "disabled indirect exit was changed\n");
            return -1;
        }
        g_free(assembly);
        g_free(text);
        g_free(slots);
    }
    g_free(path);
    g_free(assembly_path);
    g_free(text_path);
    g_free(slots_path);
    return 0;
}

static int write_large_guest_table_fixture(const char *path,
                                           size_t address_count,
                                           int local_dispatch)
{
    const size_t relocation_code_size =
        address_count * 3 * sizeof(uint32_t);
    const size_t code_size = relocation_code_size + (local_dispatch ?
        sizeof(indirect_dispatch) + sizeof(uint32_t) : 0);
    const size_t tb_offset = sizeof(LatNativeImageHeaderV2) + 8 + code_size;
    const size_t relocation_offset = tb_offset + sizeof(LatNativeTbV1);
    const size_t pc_map_offset = relocation_offset +
        address_count * sizeof(LatNativeRelocationV1);
    const size_t image_size = pc_map_offset + sizeof(LatNativePcMapV2);
    unsigned char *image = g_malloc0(image_size);
    if (!image) {
        return -1;
    }
    LatNativeImageHeaderV2 *header = (void *)image;
    memcpy(header->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    header->version = LAT_NATIVE_IMAGE_VERSION;
    header->header_size = sizeof(*header);
    header->flags = LAT_NATIVE_IMAGE_PIE;
    header->guest_entry = 0x401000;
    header->preferred_guest_base = 0x400000;
    header->guest_image_offset = sizeof(*header);
    header->guest_image_size = 1;
    header->code_offset = sizeof(*header) + 8;
    header->code_size = code_size;
    header->tb_table_offset = tb_offset;
    header->tb_count = 1;
    header->relocation_offset = relocation_offset;
    header->relocation_count = address_count;
    header->pc_map_offset = pc_map_offset;
    header->pc_map_count = 1;
    strcpy(header->lat_build_id, "aot-v2-two-level-guest-table-test-v1");

    uint32_t *code = (void *)(image + header->code_offset);
    LatNativeRelocationV1 *relocations =
        (void *)(image + relocation_offset);
    for (size_t i = 0; i < address_count; i++) {
        code[i * 3] = 12; /* destination register */
        code[i * 3 + 1] = 0x03400000u;
        code[i * 3 + 2] = 0x03400000u;
        relocations[i] = (LatNativeRelocationV1) {
            .code_offset = i * 3 * sizeof(uint32_t),
            /* Entries 0 and 1 differ only above the low 32 bits. */
            .addend = i == 1 ? INT64_C(0x100401000) : 0x401000 + i * 8,
            .kind = LAT_NATIVE_RELOC_GUEST_ADDRESS,
            .slots = 3,
        };
    }
    if (local_dispatch) {
        memcpy((unsigned char *)code + relocation_code_size,
               indirect_dispatch, sizeof(indirect_dispatch));
        code[(code_size - sizeof(uint32_t)) / sizeof(uint32_t)] = 0x50000000u;
    }
    LatNativeTbV1 *tb = (void *)(image + tb_offset);
    *tb = (LatNativeTbV1) {
        .guest_pc = 0x401000, .code_offset = 0, .code_size = code_size,
        .flags = local_dispatch ?
            LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL : 0,
        .indirect_exit_offset = local_dispatch ? relocation_code_size + 1 : 0,
    };
    LatNativePcMapV2 *map = (void *)(image + pc_map_offset);
    *map = (LatNativePcMapV2) {
        .guest_pc = 0x401000,
        .host_offset_begin = 0,
        .host_offset_end = code_size,
        .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
    };
    FILE *file = fopen(path, "wb");
    int result = file && fwrite(image, image_size, 1, file) == 1 ? 0 : -1;
    if (file && fclose(file)) {
        result = -1;
    }
    g_free(image);
    return result;
}

static int write_guest_slot_boundary_fixture(const char *path)
{
    const size_t address_count = LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT;
    const size_t relocation_code_size = address_count * 2 * sizeof(uint32_t);
    const size_t code_size = relocation_code_size +
                             sizeof(indirect_dispatch) + sizeof(uint32_t);
    const size_t tb_offset = sizeof(LatNativeImageHeaderV2) + 8 + code_size;
    const size_t relocation_offset = tb_offset + sizeof(LatNativeTbV1);
    const size_t pc_map_offset = relocation_offset +
        address_count * sizeof(LatNativeRelocationV1);
    const size_t image_size = pc_map_offset + sizeof(LatNativePcMapV2);
    unsigned char *image = g_malloc0(image_size);
    if (!image) {
        return -1;
    }
    LatNativeImageHeaderV2 *header = (void *)image;
    memcpy(header->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    header->version = LAT_NATIVE_IMAGE_VERSION;
    header->header_size = sizeof(*header);
    header->flags = LAT_NATIVE_IMAGE_PIE;
    header->guest_entry = 0x401000;
    header->preferred_guest_base = 0x400000;
    header->guest_image_offset = sizeof(*header);
    header->guest_image_size = 1;
    header->code_offset = sizeof(*header) + 8;
    header->code_size = code_size;
    header->tb_table_offset = tb_offset;
    header->tb_count = 1;
    header->relocation_offset = relocation_offset;
    header->relocation_count = address_count;
    header->pc_map_offset = pc_map_offset;
    header->pc_map_count = 1;
    strcpy(header->lat_build_id, "aot-v2-local-slot-boundary-test-v1");

    uint32_t *code = (void *)(image + header->code_offset);
    LatNativeRelocationV1 *relocations =
        (void *)(image + relocation_offset);
    for (size_t i = 0; i < address_count; i++) {
        code[i * 2] = 12; /* destination register */
        code[i * 2 + 1] = 0x03400000u;
        relocations[i] = (LatNativeRelocationV1) {
            .code_offset = i * 2 * sizeof(uint32_t),
            .addend = 0x402000 + i * 8,
            .kind = LAT_NATIVE_RELOC_GUEST_ADDRESS,
            .slots = 2,
        };
    }
    memcpy((unsigned char *)code + relocation_code_size,
           indirect_dispatch, sizeof(indirect_dispatch));
    code[(code_size - sizeof(uint32_t)) / sizeof(uint32_t)] = 0x50000000u;
    LatNativeTbV1 *tb = (void *)(image + tb_offset);
    *tb = (LatNativeTbV1) {
        .guest_pc = 0x401000,
        .code_offset = 0,
        .code_size = code_size,
        .flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL,
        .indirect_exit_offset = relocation_code_size + 1,
    };
    LatNativePcMapV2 *map = (void *)(image + pc_map_offset);
    *map = (LatNativePcMapV2) {
        .guest_pc = 0x401000,
        .host_offset_begin = 0,
        .host_offset_end = code_size,
        .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
    };
    FILE *file = fopen(path, "wb");
    int result = file && fwrite(image, image_size, 1, file) == 1 ? 0 : -1;
    if (file && fclose(file)) {
        result = -1;
    }
    g_free(image);
    return result;
}

static int test_edge_flags(const char *directory)
{
    /* All four widths, logical, arithmetic and shift flag writes. */
    const uint32_t flag_instructions[] = {
        0x003f3588, 0x003f3589, 0x003f358a, 0x003f358b,
        0x003fb190, 0x003fb191, 0x003fb192, 0x003fb193,
        0x003fb194, 0x003fb195, 0x003fb196, 0x003fb197,
        0x003fb198, 0x003fb199, 0x003fb19a, 0x003fb19b,
        0x003f3194, 0x003f3195, 0x003f3196, 0x003f3197,
        0x003f3198, 0x003f3199, 0x003f319a, 0x003f319b,
        0x003f319c, 0x003f319d, 0x003f319e, 0x003f319f,
        0x00542180, 0x00544181, 0x00548182, 0x00550183,
        0x00542184, 0x00544185, 0x00548186, 0x00550187,
        0x00542188, 0x00544189, 0x0054818a, 0x0055018b,
        0x00008180, 0x00008181, 0x00008182, 0x00008183,
        0x00008184, 0x00008185, 0x00008186, 0x00008187,
    };
    for (unsigned use = 0; use < 256; use++) {
        g_assert(lat_eflags_link_actions(use, 0, 0, 4) ==
                 (use ? 0 : LAT_EFLAGS_LINK_NOP | LAT_EFLAGS_LINK_BYPASS));
        g_assert(lat_eflags_link_actions(use, 1, 0, 4) ==
                 (use ? 0 : LAT_EFLAGS_LINK_BYPASS));
        g_assert(lat_eflags_link_actions(use, 0, UINT16_MAX, UINT16_MAX) == 0);
    }
    char *path = g_build_filename(directory, "flags.native", NULL);
    char *base_path = g_build_filename(directory, "flags-base.native", NULL);
    char *merged_path = g_build_filename(directory, "flags-merged.native",
                                         NULL);
    char *text_path = g_build_filename(directory, "text.bin", NULL);
    const unsigned mode_count = 18 + G_N_ELEMENTS(flag_instructions);
    for (unsigned mode = 0; mode < mode_count; mode++) {
        unsigned char image[1024] = {0};
        LatNativeImageHeaderV2 *h = (void *)image;
        memcpy(h->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
        h->version = LAT_NATIVE_IMAGE_VERSION;
        h->header_size = sizeof(*h);
        h->flags = LAT_NATIVE_IMAGE_X86_STATIC_EXEC |
                   LAT_NATIVE_IMAGE_CROSS_MODULE_TARGETS;
        h->guest_image_offset = sizeof(*h);
        h->guest_image_size = 8;
        h->code_offset = h->guest_image_offset + 8;
        h->code_size = 16;
        h->tb_table_offset = h->code_offset + h->code_size;
        h->tb_count = mode == 2 ? 1 : 2;
        h->relocation_offset = h->tb_table_offset +
                               h->tb_count * sizeof(LatNativeTbV1);
        h->relocation_count = 1;
        h->pc_map_offset = h->relocation_offset + sizeof(LatNativeRelocationV1);
        h->pc_map_count = h->tb_count;
        strcpy(h->lat_build_id, "flags-test");
        uint32_t *code = (void *)(image + h->code_offset);
        code[0] = 0x003f358a; /* x86sub.w t0, t1 */
        code[1] = 0x1e00000c;
        code[2] = 0x4c000184;
        code[3] = 0x03400000;
        LatNativeTbV1 *tbs = (void *)(image + h->tb_table_offset);
        tbs[0] = (LatNativeTbV1){ .guest_pc = 0x1000, .code_size = 12,
                                .eflags_instruction = code[0],
                                .eflags_offset = {1, 0} };
        if (h->tb_count == 2) {
            tbs[1] = (LatNativeTbV1){ .guest_pc = 0x2000, .code_offset = 12,
                .code_size = 4,
                .optimization_flags = LAT_NATIVE_TB_ENTRY_FLAGS_DEAD };
        }
        LatNativeRelocationV1 *rel = (void *)(image + h->relocation_offset);
        *rel = (LatNativeRelocationV1){ .code_offset = 4, .addend = 0x2000,
            .kind = LAT_NATIVE_RELOC_TB_TARGET, .slots = 2,
            .reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_0 };
        LatNativePcMapV2 *maps = (void *)(image + h->pc_map_offset);
        maps[0] = (LatNativePcMapV2){ .guest_pc = 0x1000, .host_offset_end = 12,
                                    .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE };
        if (h->tb_count == 2) {
            maps[1] = (LatNativePcMapV2){ .guest_pc = 0x2000,
                .host_offset_begin = 12, .host_offset_end = 16,
                .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE };
        }
        switch (mode) {
        case 0:
            tbs[1].optimization_flags = 0;
            break;
        case 3:
            tbs[0].eflags_offset[0] = 2;
            break;
        case 4:
            tbs[0].eflags_offset[0] = 13;
            break;
        case 5:
            code[0] = 0x0010b58c; /* add.d must not be erased */
            break;
        case 6:
            tbs[1].optimization_flags = 2;
            break;
        case 7:
            tbs[0].eflags_offset[0] = 0;
            break;
        case 8:
            tbs[0].eflags_offset[0] = 0;
            tbs[0].eflags_offset[1] = 1;
            rel->reserved = LAT_NATIVE_SYMBOL_JIRL_EPILOGUE_RET_ID_1;
            break;
        case 9:
            rel->reserved = LAT_NATIVE_SYMBOL_EPILOGUE_RET_ID_0;
            break;
        case 10:
            h->version = 2;
            break;
        case 12:
        case 13:
        case 14:
        case 15:
            code[0] = 0x03400000;
            tbs[0].eflags_offset[0] = 0;
            tbs[0].eflags_stub_offset[0] = mode == 14 ? 2 : 1;
            if (mode == 13) {
                tbs[1].optimization_flags = 0;
            } else if (mode == 15) {
                code[0] = 0x003f358a;
            }
            break;
        case 16:
            code[0] = tbs[0].eflags_instruction = 0x003f9490; /* x86and.b */
            break;
        case 17:
            h->version = 3;
            break;
        }
        if (mode >= 18) {
            code[0] = tbs[0].eflags_instruction = flag_instructions[mode - 18];
        }
        size_t size = h->pc_map_offset + h->pc_map_count * sizeof(*maps);
        if (mode == 11) {
            size--;
        }
        g_assert(g_file_set_contents(path, (const char *)image, size, NULL));
        char error[256] = {0};
        int rc = lat_aot_v2_emit_module_sources(path, directory, error,
                                               sizeof(error));
        if ((mode >= 3 && mode <= 6) || mode == 10 || mode == 11 ||
            mode == 14 || mode == 15 || mode == 17) {
            g_assert(rc != 0);
            continue;
        }
        g_assert(rc == 0);
        gchar *text = NULL;
        g_assert(g_file_get_contents(text_path, &text, NULL, NULL));
        uint32_t expected = (mode == 1 || mode == 8 || mode == 13 ||
                             mode == 16 || mode >= 18) ?
                             0x03400000u : 0x003f358au;
        if (mode == 12) {
            expected = 0x50000c00u; /* bypass the entire stub to TB+12 */
        }
        g_assert(*(uint32_t *)text == expected);
        g_free(text);
        if (mode == 2) {
            g_assert(g_file_set_contents(base_path, (const char *)image,
                                         size, NULL));
        }
        if (mode == 7) {
            /* The base edge gains a target supplied by the delta. */
            g_assert(lat_native_image_merge_files(base_path, path, merged_path,
                                                   error, sizeof(error)) == 0);
            g_assert(lat_aot_v2_emit_module_sources(merged_path, directory,
                                                    error, sizeof(error)) == 0);
            g_assert(g_file_get_contents(text_path, &text, NULL, NULL));
            g_assert(*(uint32_t *)text == 0x03400000u);
            g_free(text);
        }
    }
    g_remove(path);
    g_remove(base_path);
    g_remove(merged_path);
    g_free(path);
    g_free(base_path);
    g_free(merged_path);
    g_free(text_path);
    return 0;
}

static int test_distant_runtime_exit(const char *directory)
{
    const size_t code_size = (128u << 20) + 4096;
    const size_t code_offset = sizeof(LatNativeImageHeaderV2) + 8;
    const size_t tb_offset = code_offset + code_size;
    const size_t relocation_offset = tb_offset + 3 * sizeof(LatNativeTbV1);
    const size_t map_offset = relocation_offset +
        2 * sizeof(LatNativeRelocationV1);
    const size_t image_size = map_offset + 3 * sizeof(LatNativePcMapV2);
    g_autofree unsigned char *image = g_malloc0(image_size);
    LatNativeImageHeaderV2 *h = (void *)image;
    memcpy(h->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    h->version = LAT_NATIVE_IMAGE_VERSION;
    h->header_size = sizeof(*h);
    h->guest_entry = 0x401000;
    h->preferred_guest_base = 0x400000;
    h->guest_image_offset = sizeof(*h);
    h->guest_image_size = 1;
    h->code_offset = code_offset;
    h->code_size = code_size;
    h->tb_table_offset = tb_offset;
    h->tb_count = 3;
    h->relocation_offset = relocation_offset;
    h->relocation_count = 2;
    h->pc_map_offset = map_offset;
    h->pc_map_count = 3;
    strcpy(h->lat_build_id, "aot-v2-distant-runtime-exit-test");
    uint32_t *code = (void *)(image + code_offset);
    code[0] = 0x58000000u;
    code[1] = 0x50000000u;
    code[2] = 0x03400000u;
    code[code_size / 4 - 1] = 0x03400000u;
    LatNativeTbV1 *tbs = (void *)(image + tb_offset);
    tbs[0] = (LatNativeTbV1) {
        .guest_pc = 0x401000, .code_offset = 0, .code_size = 4, .flags = 3,
    };
    tbs[1] = (LatNativeTbV1) {
        .guest_pc = 0x402000, .code_offset = 4, .code_size = 8, .flags = 3,
    };
    tbs[2] = (LatNativeTbV1) {
        .guest_pc = 0x403000, .code_offset = code_size - 4,
        .code_size = 4, .flags = 3,
    };
    LatNativeRelocationV1 *relocs = (void *)(image + relocation_offset);
    relocs[0] = (LatNativeRelocationV1) {
        .code_offset = 0, .addend = 0x402000,
        .kind = LAT_NATIVE_RELOC_TB_TARGET, .target = 3, .slots = 1,
        .reserved = LAT_NATIVE_SYMBOL_EPILOGUE_RET_0,
    };
    relocs[1] = (LatNativeRelocationV1) {
        .code_offset = 4, .kind = LAT_NATIVE_RELOC_RUNTIME_SYMBOL,
        .target = LAT_NATIVE_SYMBOL_EPILOGUE_RET_0, .slots = 2,
    };
    LatNativePcMapV2 *maps = (void *)(image + map_offset);
    for (size_t i = 0; i < 3; i++) {
        maps[i] = (LatNativePcMapV2) {
            .guest_pc = tbs[i].guest_pc,
            .host_offset_begin = tbs[i].code_offset,
            .host_offset_end = tbs[i].code_offset + tbs[i].code_size,
            .flags = LAT_NATIVE_PC_MAP_DYNAMIC_STATE,
        };
    }
    g_autofree char *input = g_build_filename(directory, "distant.latnative", NULL);
    g_autofree char *tb_path = g_build_filename(directory, "tbs.bin", NULL);
    g_autofree char *text_path = g_build_filename(directory, "text.bin", NULL);
    char error[256] = {0};
    gchar *tb_data = NULL;
    gchar *text = NULL;
    gsize tb_size = 0, text_size = 0;
    int failed = !g_file_set_contents(input, (const char *)image, image_size, NULL) ||
        lat_aot_v2_emit_module_sources(input, directory, error, sizeof(error)) ||
        !g_file_get_contents(tb_path, &tb_data, &tb_size, NULL) ||
        !g_file_get_contents(text_path, &text, &text_size, NULL);
    if (!failed) {
        const uint32_t *words = (const void *)text;
        failed = tb_size != 3 * sizeof(LatAotTbCompactV1) ||
            text_size != code_size ||
            (words[0] & 0xfc0003ffu) != 0x58000000u ||
            ((words[0] >> 10) & 0xffffu) != 1 ||
            (words[1] & 0xfe00001fu) != 0x1e00000cu ||
            (words[2] & 0xfc0003ffu) != 0x4c000180u;
        int64_t upper = (int64_t)(int32_t)(words[1] << 7) >> 12;
        int64_t lower = (int16_t)(words[2] >> 10);
        int64_t target = 4 + upper * (INT64_C(1) << 18) + lower * 4;
        failed |= target != (int64_t)code_size +
            LAT_NATIVE_SYMBOL_EPILOGUE_RET_0 * 4;
    }
    if (failed) fprintf(stderr, "distant runtime tail exit lost TB coverage: %s\n", error);
    g_free(text);
    g_free(tb_data);
    g_remove(input);
    return failed ? -1 : 0;
}

int main(void)
{
    g_autofree char *directory = g_build_filename(g_get_tmp_dir(),
        "latc-aot-v2-module-pack-XXXXXX", NULL);
    if (!g_mkdtemp(directory)) {
        perror("create test directory");
        return 1;
    }
    char *image_path = g_build_filename(directory, "fixture.latnative", NULL);
    if (test_distant_runtime_exit(directory)) {
        g_free(image_path);
        return 1;
    }
    if (test_unrelated_physical_target(directory) ||
        test_pc_map_compact_fallback(directory) ||
        test_tb_compact_fallback(directory) ||
        test_primary_tb_aliases(directory)) {
        g_free(image_path);
        return 1;
    }
    test_edge_flags(directory);
    char error[256] = {0};
    if (write_fixture(image_path, 0, 0, 0, 0) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error))) {
        fprintf(stderr, "cannot emit test module: %s\n", error);
        g_free(image_path);
        return 1;
    }
    char *metadata_path = g_build_filename(directory, "module.c", NULL);
    char *text_path = g_build_filename(directory, "text.bin", NULL);
    char *tbs_path = g_build_filename(directory, "tbs.bin", NULL);
    char *maps_path = g_build_filename(directory, "pc-maps.bin", NULL);
    char *slots_path = g_build_filename(directory, "guest-slots.bin", NULL);
    gchar *text = NULL;
    gsize text_size = 0;
    if (!g_file_get_contents(text_path, &text, &text_size, NULL) ||
        text_size != 28) {
        fprintf(stderr, "cannot read emitted module text\n");
        g_free(text_path);
        g_free(image_path);
        return 1;
    }
    gchar *maps = NULL;
    gsize maps_size = 0;
    if (!g_file_get_contents(maps_path, &maps, &maps_size, NULL) ||
        maps_size != 2 * sizeof(LatAotPcMapCompactV1) ||
        ((LatAotPcMapCompactV1 *)maps)[0].stack_pointer_delta != -8 ||
        ((LatAotPcMapCompactV1 *)maps)[0].host_size != 24 ||
        ((LatAotPcMapCompactV1 *)maps)[1].stack_pointer_delta != 0) {
        fprintf(stderr, "stack delta PC map was not preserved\n");
        g_free(maps);
        g_free(text);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    gchar *metadata = NULL;
    if (!g_file_get_contents(metadata_path, &metadata, NULL, NULL) ||
        !strstr(metadata, "LAT_AOT_MODULE_COMPACT_PC_MAP") ||
        !strstr(metadata, "LAT_AOT_MODULE_COMPACT_TB_TABLE")) {
        fprintf(stderr, "compact module flags were not emitted\n");
        g_free(metadata);
        g_free(maps);
        g_free(text);
        return 1;
    }
    g_free(metadata);
    g_free(maps);
    char *assembly_path = g_build_filename(directory, "module.S", NULL);
    for (int variant = 1; variant <= 3; variant++) {
        gchar *variant_text = NULL;
        gsize variant_size = 0;
        if (write_fixture(image_path, 0, 0, 0, variant) ||
            lat_aot_v2_emit_module_sources(image_path, directory,
                                           error, sizeof(error)) ||
            !g_file_get_contents(text_path, &variant_text,
                                 &variant_size, NULL) || variant_size != 28) {
            fprintf(stderr, "cannot emit exit variant %d: %s\n",
                    variant, error);
            return 1;
        }
        const uint32_t *words = (const void *)variant_text;
        uint32_t first = variant == 3 ? 0x50001800u :
                         variant == 1 ? 0x18000041u : 0x18000044u;
        uint32_t second = variant == 3 ? 0x03400000u : 0x50001400u;
        if (words[0] != first || words[1] != second) {
            fprintf(stderr, "exit variant %d changed link semantics\n",
                    variant);
            g_free(variant_text);
            return 1;
        }
        g_free(variant_text);
    }
    gchar *assembly = NULL;
    if (!g_file_get_contents(assembly_path, &assembly, NULL, NULL) ||
        !strstr(assembly, ".section .data.rel.ro.lat.abi,\"aw\",@progbits") ||
        !strstr(assembly, ".8byte lat_aot_runtime_abi_version\n") ||
        strstr(assembly, "b lat_aot_runtime_abi_version\n")) {
        fprintf(stderr, "ABI import anchor must not use a range-limited branch\n");
        g_free(assembly);
        return 1;
    }
    g_free(assembly);
    assembly = NULL;
    if (!g_file_get_contents(assembly_path, &assembly, NULL, NULL) ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_log2") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_pow") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_sincos") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_fprem") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_fbst_st0") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_aesenc_xmm") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_aesenclast_xmm") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_sha1nexte") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_sha256rnds2_xmm0") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_raise_int") ||
        !has_runtime_got_target(assembly, "lat_aot_runtime_xgetbv") ||
        !strstr(assembly, "b .Llat_aot_runtime_target_1\n") ||
        !has_runtime_got_target(assembly,
                                "lat_aot_runtime_epilogue_ret_id_1") ||
        !strstr(assembly, "jirl $zero,$t0,0\n") ||
        strstr(assembly, "b lat_aot_runtime_")) {
        fprintf(stderr, "host math AOT runtime trampolines were not emitted\n");
        g_free(assembly);
        g_free(assembly_path);
        g_free(text);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    g_free(assembly);
    gchar *missing_text = NULL;
    gsize missing_text_size = 0;
    if (write_fixture(image_path, 0, 0, 1, 0) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error)) ||
        !g_file_get_contents(text_path, &missing_text,
                             &missing_text_size, NULL) ||
        missing_text_size != 24 ||
        (((const uint32_t *)missing_text)[0] & 0xfe00001fu) !=
            0x1e00000cu ||
        (((const uint32_t *)missing_text)[1] & 0xfc0003ffu) !=
            0x4c000184u) {
        fprintf(stderr, "cross-shard fallback TB was not emitted: %s\n",
                error);
        g_free(missing_text);
        g_free(text);
        g_free(assembly_path);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    g_free(missing_text);
    if (write_large_guest_table_fixture(
            image_path, LAT_AOT_V2_CONTEXT_GUEST_SLOT_LIMIT + 1, 0) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error))) {
        fprintf(stderr, "cannot emit two-level guest table: %s\n", error);
        g_free(text);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    gchar *slots = NULL;
    gsize slots_size = 0;
    if (!g_file_get_contents(metadata_path, &metadata, NULL, NULL) ||
        !strstr(metadata, "LAT_AOT_MODULE_TWO_LEVEL_GUEST_SLOTS") ||
        strstr(metadata, "LAT_AOT_MODULE_THREE_LEVEL_GUEST_SLOTS") ||
        !g_file_get_contents(slots_path, &slots, &slots_size, NULL) ||
        slots_size != 257 * sizeof(LatAotGuestSlotV2) ||
        ((LatAotGuestSlotV2 *)slots)[256].guest_rva != 0x1800 ||
        ((LatAotGuestSlotV2 *)slots)[256].fp_offset != -16 ||
        ((LatAotGuestSlotV2 *)slots)[256].reserved != 0) {
        fprintf(stderr, "257-entry two-level guest table was not emitted\n");
        g_free(slots);
        g_free(metadata);
        g_free(text);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    g_free(slots);
    slots = NULL;
    g_free(metadata);
    metadata = NULL;
    if (write_large_guest_table_fixture(
            image_path, LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT + 1, 0) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error)) ||
        !g_file_get_contents(metadata_path, &metadata, NULL, NULL) ||
        !strstr(metadata, "LAT_AOT_MODULE_THREE_LEVEL_GUEST_SLOTS") ||
        strstr(metadata, "LAT_AOT_MODULE_PRECISE_PC_MAP|"
                         "LAT_AOT_MODULE_TWO_LEVEL_GUEST_SLOTS") ||
        !g_file_get_contents(slots_path, &slots, &slots_size, NULL) ||
        slots_size != 65537 * sizeof(LatAotGuestSlotV2) ||
        ((LatAotGuestSlotV2 *)slots)[0].guest_rva != 0x1000 ||
        ((LatAotGuestSlotV2 *)slots)[1].guest_rva != UINT64_C(0x100001000) ||
        ((LatAotGuestSlotV2 *)slots)[65536].guest_rva != 0x81000 ||
        ((LatAotGuestSlotV2 *)slots)[65536].fp_offset != -16 ||
        ((LatAotGuestSlotV2 *)slots)[65536].reserved != 0) {
        fprintf(stderr, "65537-entry three-level guest table failed: %s\n",
                error[0] ? error : "invalid metadata");
        g_free(metadata);
        g_free(slots);
        g_free(text);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    g_free(slots);
    g_free(metadata);
    gchar *three_assembly = NULL;
    gchar *three_metadata = NULL;
    gchar *three_slots = NULL;
    gchar *three_text = NULL;
    gsize three_slots_size = 0;
    gsize three_text_size = 0;
    const size_t three_dispatch_offset =
        (LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT + 1) *
        3 * sizeof(uint32_t);
    const uint32_t three_base[] = {
        0x28ffe2ccu, 0x28c0018cu, 0x28c0018cu,
    };
    if (write_large_guest_table_fixture(
            image_path, LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT + 1, 1) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error)) ||
        !g_file_get_contents(assembly_path, &three_assembly, NULL, NULL) ||
        !g_file_get_contents(metadata_path, &three_metadata, NULL, NULL) ||
        !g_file_get_contents(slots_path, &three_slots,
                             &three_slots_size, NULL) ||
        !g_file_get_contents(text_path, &three_text,
                             &three_text_size, NULL) ||
        !strstr(three_metadata, "LAT_AOT_MODULE_THREE_LEVEL_GUEST_SLOTS") ||
        !strstr(three_assembly, ".Llat_local_targets:\n") ||
        !strstr(three_assembly,
                 ".word 0x28ffe2cc\n"
                 ".word 0x28c0018c\n"
                 ".word 0x28c0018c\n"
                 "sub.d $t0,$r21,$t0\n") ||
        !strstr(three_assembly, "la.pcrel $t1,.Llat_local_targets\n") ||
        !strstr(three_assembly, "alsl.d $t2,$t0,$t1,2\n") ||
        !strstr(three_assembly, "add.d $a7,$a7,$t1\n"
                                "jr $a7\n") ||
        !strstr(three_assembly, "ld.d $t0,$a7,0\n") ||
        !strstr(three_assembly, "ld.d $a7,$a7,8\n") ||
        !strstr(three_assembly, ".rept 17\n") ||
        three_slots_size !=
            (LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT + 1) *
            sizeof(LatAotGuestSlotV2) ||
        three_text_size != three_dispatch_offset +
            sizeof(indirect_dispatch) + sizeof(uint32_t) ||
        memcmp(three_text + three_dispatch_offset,
               three_base, sizeof(three_base))) {
        fprintf(stderr, "three-level local dispatch base failed: %s\n",
                error[0] ? error : "invalid output");
        g_free(three_assembly);
        g_free(three_metadata);
        g_free(three_slots);
        g_free(three_text);
        g_free(text);
        g_free(assembly_path);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    g_free(three_assembly);
    g_free(three_metadata);
    g_free(three_slots);
    g_free(three_text);
    gchar *boundary_assembly = NULL;
    gchar *boundary_metadata = NULL;
    gchar *boundary_slots = NULL;
    gchar *boundary_text = NULL;
    gsize boundary_slots_size = 0;
    gsize boundary_text_size = 0;
    const size_t boundary_dispatch_offset =
        LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT * 2 * sizeof(uint32_t);
    const size_t boundary_code_size = boundary_dispatch_offset +
        sizeof(indirect_dispatch) + sizeof(uint32_t);
    if (write_guest_slot_boundary_fixture(image_path) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error)) ||
        !g_file_get_contents(assembly_path, &boundary_assembly, NULL, NULL) ||
        !g_file_get_contents(metadata_path, &boundary_metadata, NULL, NULL) ||
        !g_file_get_contents(slots_path, &boundary_slots,
                             &boundary_slots_size, NULL) ||
        !g_file_get_contents(text_path, &boundary_text,
                             &boundary_text_size, NULL) ||
        !strstr(boundary_metadata, "LAT_AOT_MODULE_TWO_LEVEL_GUEST_SLOTS") ||
        strstr(boundary_metadata, "LAT_AOT_MODULE_THREE_LEVEL_GUEST_SLOTS") ||
        strstr(boundary_assembly, ".Llat_local_targets:\n") ||
        boundary_slots_size !=
            LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT *
            sizeof(LatAotGuestSlotV2) ||
        boundary_text_size != boundary_code_size ||
        memcmp(boundary_text + boundary_dispatch_offset,
               indirect_dispatch, sizeof(indirect_dispatch))) {
        fprintf(stderr, "local dispatch changed two-level slot boundary: %s\n",
                error[0] ? error : "invalid output");
        g_free(boundary_assembly);
        g_free(boundary_metadata);
        g_free(boundary_slots);
        g_free(boundary_text);
        g_free(text);
        g_free(assembly_path);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    const LatAotGuestSlotV2 *boundary_entries =
        (const void *)boundary_slots;
    if (boundary_entries[0].guest_rva != 0x2000 ||
        boundary_entries[LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT - 1]
            .guest_rva != 0x81ff8 ||
        boundary_entries[LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT - 1]
            .fp_offset != -2048) {
        fprintf(stderr, "two-level slot boundary contents are invalid\n");
        return 1;
    }
    g_free(boundary_assembly);
    g_free(boundary_metadata);
    g_free(boundary_slots);
    g_free(boundary_text);
    const uint32_t *code = (const void *)text;
    if (code[0] != 0x50001800u || code[1] != 0x03400000u ||
        code[2] != 0x03400000u ||
        (code[3] & 0xfc000000u) != 0x50000000u ||
        code[4] == 0x50000000u || code[5] != 0x03400000u) {
        fprintf(stderr, "AOT v2 TB target pair was not direct-linked\n");
        g_free(text);
        g_free(text_path);
        g_free(image_path);
        return 1;
    }
    memset(error, 0, sizeof(error));
    gchar *incomplete_metadata = NULL;
    gchar *incomplete_tbs = NULL;
    gsize incomplete_tbs_size = 0;
    if (write_fixture(image_path, 0, 1, 0, 0) ||
        lat_aot_v2_emit_module_sources(image_path, directory,
                                       error, sizeof(error)) ||
        !g_file_get_contents(metadata_path, &incomplete_metadata,
                             NULL, NULL) ||
        !g_file_get_contents(tbs_path, &incomplete_tbs,
                             &incomplete_tbs_size, NULL) ||
        incomplete_tbs_size != sizeof(LatAotTbCompactV1)) {
        fprintf(stderr, "incomplete PC-map TB was not isolated: %s\n",
                error);
        g_free(incomplete_metadata);
        g_free(incomplete_tbs);
        g_free(text);
        g_free(text_path);
        g_free(metadata_path);
        g_free(image_path);
        return 1;
    }
    g_free(incomplete_tbs);
    g_free(incomplete_metadata);
    memset(error, 0, sizeof(error));
    if (write_fixture(image_path, 1, 0, 0, 0) ||
        !lat_aot_v2_emit_module_sources(image_path, directory,
                                        error, sizeof(error)) ||
        !strstr(error, "overlap")) {
        fprintf(stderr, "overlapping AOT v2 TBs were accepted: %s\n", error);
        g_free(text);
        g_free(text_path);
        g_free(image_path);
        return 1;
    }
    g_free(text);
    test_conditional_fallthrough(directory);
    if (test_conditional_exits(directory) || test_indirect_exits(directory)) {
        return 1;
    }
    g_remove(text_path);
    g_remove(tbs_path);
    g_remove(maps_path);
    g_remove(slots_path);
    g_remove(metadata_path);
    g_remove(assembly_path);
    g_remove(image_path);
    g_rmdir(directory);
    g_free(assembly_path);
    g_free(metadata_path);
    g_free(text_path);
    g_free(tbs_path);
    g_free(maps_path);
    g_free(slots_path);
    g_free(image_path);
    puts("test-aot-v2-module-pack: PASS");
    return 0;
}
