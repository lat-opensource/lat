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
    segment_begin = source.index("static const aot_segment *find_tb_segment(")
    segment_end = source.index("\nstatic int read_guest(", segment_begin)
    strip_begin = source.index("static void strip_process_local_search_data(")
    strip_end = source.index("\n#endif", strip_begin)
    order_begin = source.index("static gint compare_native_pc_map(")
    order_end = source.index("\nstatic bool native_tb_target_exists(", order_begin)
    target_end = source.index("\nstatic GArray *pe32_highlow_rvas(", order_end)
    index_begin = source.index("typedef struct NativeTargetIndex {", target_end)
    index_end = source.index("\nstatic bool guest_executable_address(", index_begin)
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
typedef struct { uint32_t segments_num; } aot_header;
typedef struct {
    uint64_t segment_tbs_offset;
    uint32_t segment_tbs_num;
} aot_segment;
typedef struct { uint64_t code_offset, code_size, search_offset; } LatNativeTuV1;
typedef struct { uint64_t guest_pc; uint32_t flags; } LatNativeTbV1;
typedef struct {
    uint64_t guest_pc, host_offset_begin, host_offset_end;
    uint32_t state_record_offset, flags;
} LatNativePcMapV2;
'''
    checks = r'''
static void check_segments(void)
{
    aot_header header = {.segments_num = 2};
    aot_segment segments[2] = {0};
    aot_tb segment_tbs[4] = {0};
    segments[0].segment_tbs_offset =
        (uintptr_t)&segment_tbs[0] - (uintptr_t)&header;
    segments[0].segment_tbs_num = 2;
    segments[1].segment_tbs_offset =
        (uintptr_t)&segment_tbs[2] - (uintptr_t)&header;
    segments[1].segment_tbs_num = 2;
    uint32_t segment_index = 0;
    assert(find_tb_segment_forward(&header, segments, &segment_tbs[0],
                                   &segment_index) == &segments[0]);
    assert(find_tb_segment_forward(&header, segments, &segment_tbs[1],
                                   &segment_index) == &segments[0]);
    assert(find_tb_segment_forward(&header, segments, &segment_tbs[2],
                                   &segment_index) == &segments[1]);
    assert(find_tb_segment_forward(&header, segments, &segment_tbs[1],
                                   &segment_index) == &segments[0]);
    assert(!find_tb_segment_forward(&header, segments, &segment_tbs[0] + 4,
                                    &segment_index));
}

static void check_tu_ranges(bool pooled)
{
    uint8_t code[32];
    aot_tb tbs[] = {
        { .is_first_tb = 1, .bool_flags = IS_TU_TB,
          .tb_cache_offset = 80, .tb_cache_size = 16, .tu_size = 16,
          .tu_search_addr_offset = 8 },
        { .is_first_tb = 1, .tb_cache_offset = 64, .tb_cache_size = 16,
          .tu_size = 16 },
    };
    GPtrArray *storage = NULL;
    GArray *tb_ranges = NULL;
    GArray *tus = g_array_new(FALSE, FALSE, sizeof(LatNativeTuV1));
    NativeTuRange pool[G_N_ELEMENTS(tbs)];
    NativeTuRange *ranges = pooled ? pool : NULL;
    assert(!collect_native_tu_ranges(tbs, 2, sizeof(code), 64,
                                     ranges, &storage, &tb_ranges));
    assert(!extract_native_tus(tus, storage));
    assert(tus->len == 2);
    assert(native_tu_index_for_offset(tus, UINT64_MAX) == -1);
    assert(g_array_index(tus, LatNativeTuV1, 0).code_offset == 0);
    assert(g_array_index(tus, LatNativeTuV1, 0).search_offset == 16);
    assert(g_array_index(tus, LatNativeTuV1, 1).code_offset == 16);
    assert(g_array_index(tus, LatNativeTuV1, 1).search_offset == 24);
    assert(tb_ranges->len == 2);
    assert(g_array_index(tb_ranges, uint32_t, 0) == 1);
    assert(g_array_index(tb_ranges, uint32_t, 1) == 0);
    memset(code, 0xa5, sizeof(code));
    strip_process_local_search_data(code, storage);
    for (unsigned i = 0; i < 24; i++) assert(code[i] == 0xa5);
    for (unsigned i = 24; i < 32; i++) assert(code[i] == 0);
    g_clear_pointer(&storage, g_ptr_array_unref);
    g_clear_pointer(&tb_ranges, g_array_unref);
    aot_tb sorted_tbs[] = {tbs[1], tbs[0]};
    sorted_tbs[0].is_first_tb = 1;
    sorted_tbs[1].is_first_tb = 1;
    assert(!collect_native_tu_ranges(sorted_tbs, 2, sizeof(code), 64,
                                     ranges, &storage, &tb_ranges));
    assert(tb_ranges->len == 2);
    assert(g_array_index(tb_ranges, uint32_t, 0) == 0);
    assert(g_array_index(tb_ranges, uint32_t, 1) == 1);
    g_clear_pointer(&storage, g_ptr_array_unref);
    g_clear_pointer(&tb_ranges, g_array_unref);
    tbs[0].tu_search_addr_offset = 17;
    assert(collect_native_tu_ranges(tbs, 2, sizeof(code), 64,
                                    ranges, &storage, &tb_ranges));
    assert(!storage && !tb_ranges);
    g_array_free(tus, TRUE);
}

static void check_target_index(void)
{
    GArray *tbs = g_array_new(FALSE, FALSE, sizeof(LatNativeTbV1));
    const LatNativeTbV1 rows[] = {
        {0, 2}, {16, 1}, {16, 3}, {128, 0}, {4096, 3}, {UINT64_MAX, 2},
    };
    const uint64_t pcs[] = {0, 4, 16, 17, 128, 4096, 4100, UINT64_MAX};
    for (unsigned nonempty = 0; nonempty < 2; ++nonempty) {
        if (nonempty) {
            g_array_append_vals(tbs, rows, G_N_ELEMENTS(rows));
        }
        NativeTargetIndex index = {0};
        native_target_index_init(&index, tbs);
        assert(index.entries);
        for (unsigned i = 0; i < G_N_ELEMENTS(pcs); ++i) {
            for (uint32_t flags = 0; flags < 5; ++flags) {
                assert(native_index_target_exists(&index, pcs[i], flags) ==
                       native_tb_target_exists(tbs, pcs[i], flags));
            }
        }
        g_free(index.entries);
    }
    g_array_free(tbs, TRUE);
}

int main(void)
{
    check_segments();
    check_tu_ranges(false);
    check_tu_ranges(true);
    check_target_index();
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
            harness + source[segment_begin:segment_end] +
            source[begin:end] + source[strip_begin:strip_end] +
            source[order_begin:target_end] + source[index_begin:index_end] + checks)
        subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu99", "-Wall", "-Wextra", "-Werror", str(path / "test.c"),
            "-o", str(path / "test"), *flags,
        ], check=True)
        subprocess.run([str(path / "test")], check=True)
    print("test-native-search-data: PASS")


if __name__ == "__main__":
    main()
