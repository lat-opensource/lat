#!/usr/bin/env python3
"""Exercise shared native record preparation against synthetic AOT data."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[3]
    source = (root / "target/i386/latx/sbt/latc_native_export.c").read_text()
    begin = source.index("typedef struct NativeTuRange {")
    end = source.index("\nstatic int extract_native_pc_maps(", begin)
    strip_begin = source.index("static void strip_process_local_search_data(")
    strip_end = source.index("\n#endif", strip_begin)
    order_begin = source.index("static gint compare_native_pc_map(")
    order_end = source.index("\nstatic bool native_tb_target_exists(", order_begin)
    harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>
#define CONFIG_LATX_TU 1
#define IS_TU_TB 1
typedef struct {
    unsigned is_first_tb, offset_in_tu, bool_flags;
    uint64_t tb_cache_offset, tb_cache_size, tu_size, tu_search_addr_offset;
} aot_tb;
typedef struct { uint64_t code_offset, code_size, search_offset; } LatNativeTuV1;
typedef struct {
    uint64_t guest_pc, host_offset_begin, host_offset_end;
    uint32_t state_record_offset, flags;
} LatNativePcMapV2;
'''
    checks = r'''
int main(void)
{
    uint8_t code[32];
    aot_tb tbs[] = {
        { .is_first_tb = 1, .bool_flags = IS_TU_TB,
          .tb_cache_offset = 80, .tb_cache_size = 16, .tu_size = 16,
          .tu_search_addr_offset = 8 },
        { .is_first_tb = 1, .tb_cache_offset = 64, .tb_cache_size = 16,
          .tu_size = 16 },
    };
    GHashTable *ranges = NULL;
    GPtrArray *storage = NULL;
    GArray *tus = g_array_new(FALSE, FALSE, sizeof(LatNativeTuV1));
    assert(!collect_native_tu_ranges(tbs, 2, sizeof(code), 64, &ranges, &storage));
    assert(!extract_native_tus(tus, storage));
    assert(tus->len == 2);
    assert(g_array_index(tus, LatNativeTuV1, 0).code_offset == 0);
    assert(g_array_index(tus, LatNativeTuV1, 0).search_offset == 16);
    assert(g_array_index(tus, LatNativeTuV1, 1).code_offset == 16);
    assert(g_array_index(tus, LatNativeTuV1, 1).search_offset == 24);
    const uint64_t second_tu = 16;
    const NativeTuRange *range = g_hash_table_lookup(ranges, &second_tu);
    assert(range && range->search_begin == 24);
    memset(code, 0xa5, sizeof(code));
    strip_process_local_search_data(code, storage);
    for (unsigned i = 0; i < 24; i++) assert(code[i] == 0xa5);
    for (unsigned i = 24; i < 32; i++) assert(code[i] == 0);
    g_clear_pointer(&ranges, g_hash_table_destroy);
    g_clear_pointer(&storage, g_ptr_array_unref);
    tbs[0].tu_search_addr_offset = 17;
    assert(collect_native_tu_ranges(tbs, 2, sizeof(code), 64, &ranges, &storage));
    assert(!ranges && !storage);
    g_array_set_size(tus, 0);
    assert(native_tu_index_for_offset(tus, 0) == -1);
    const LatNativeTuV1 entries[] = {{4, 8, 0}, {16, 4, 0}, {24, 8, 0}};
    g_array_append_vals(tus, entries, G_N_ELEMENTS(entries));
    for (unsigned offset = 0; offset <= 32; offset++) {
        int expected = -1;
        for (unsigned i = 0; i < G_N_ELEMENTS(entries); i++) {
            if (offset >= entries[i].code_offset &&
                offset - entries[i].code_offset < entries[i].code_size)
                expected = i;
        }
        assert(native_tu_index_for_offset(tus, offset) == expected);
    }
    assert(native_tu_index_for_offset(tus, UINT64_MAX) == -1);
    g_array_free(tus, TRUE);
    GArray *maps = g_array_new(FALSE, FALSE, sizeof(LatNativePcMapV2));
    const LatNativePcMapV2 ordered[] = {
        {.guest_pc = 3, .host_offset_begin = 8, .host_offset_end = 16},
        {.guest_pc = 2, .host_offset_begin = 16, .host_offset_end = 24},
        {.guest_pc = 1, .host_offset_begin = 24, .host_offset_end = 32},
    };
    g_array_append_vals(maps, ordered, G_N_ELEMENTS(ordered));
    sort_native_pc_maps(maps);
    for (unsigned i = 0; i < G_N_ELEMENTS(ordered); i++)
        assert(g_array_index(maps, LatNativePcMapV2, i).host_offset_begin ==
               ordered[i].host_offset_begin);
    g_array_set_size(maps, 0);
    const LatNativePcMapV2 unordered[] = {
        {.guest_pc = 3, .host_offset_begin = 24, .host_offset_end = 32},
        {.guest_pc = 1, .host_offset_begin = 8, .host_offset_end = 16},
        {.guest_pc = 2, .host_offset_begin = 16, .host_offset_end = 24},
    };
    g_array_append_vals(maps, unordered, G_N_ELEMENTS(unordered));
    sort_native_pc_maps(maps);
    for (unsigned i = 0; i < G_N_ELEMENTS(unordered); i++) {
        assert(g_array_index(maps, LatNativePcMapV2, i).host_offset_begin ==
               (8 + i * 8));
        assert(g_array_index(maps, LatNativePcMapV2, i).guest_pc == 1 + i);
    }
    g_array_free(maps, TRUE);
    return 0;
}
'''
    flags = shlex.split(subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "glib-2.0"], text=True))
    with tempfile.TemporaryDirectory(prefix="latc-native-search-") as temp:
        path = Path(temp)
        (path / "test.c").write_text(
            harness + source[begin:end] + source[strip_begin:strip_end] +
            source[order_begin:order_end] + checks)
        subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu99", "-Wall", "-Wextra", "-Werror", str(path / "test.c"),
            "-o", str(path / "test"), *flags,
        ], check=True)
        subprocess.run([str(path / "test")], check=True)
    print("test-native-search-data: PASS")


if __name__ == "__main__":
    main()
