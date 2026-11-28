#include "module-loader.h"

#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(LAT_AOT_PC_MAP_HAS_LSX) || defined(LAT_AOT_PC_MAP_HAS_LASX)
#include <sys/auxv.h>
#endif
#ifdef LAT_AOT_PC_MAP_HAS_LSX
#include "pc-map-lsx.h"

static void test_compact_pc_map_lsx(void)
{
    if (!(getauxval(AT_HWCAP) & (1UL << 4))) {
        return;
    }
    _Alignas(16) const LatAotPcMapCompactV1 valid[] = {
        {UINT64_C(0x8000000000000000), 10, 5, -8},
        {7, 15, 3, 0},
        {UINT64_MAX, 20, 10, 24},
        {12, UINT32_MAX, 20, 0},
    };
    const uint64_t limit = (uint64_t)UINT32_MAX + 20;
    uint64_t prior = 10;
    LatAotRvaBoundsV2 rvas = {UINT64_MAX, 0};
    assert(lat_aot_compact_pc_map_lsx(valid, 2, limit, &prior, &rvas));
    assert(rvas.first == 7 && rvas.last == valid[0].guest_rva && prior == 18);
    assert(lat_aot_compact_pc_map_lsx(valid + 2, 2, limit, &prior, &rvas));
    assert(rvas.first == 7 && rvas.last == UINT64_MAX && prior == limit);
    assert(!lat_aot_compact_pc_map_lsx(valid + 2, 2, limit, &prior, &rvas));
    assert(prior == limit && rvas.first == 7 && rvas.last == UINT64_MAX);

    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); ++i) {
        for (int rule = 0; rule < 4; ++rule) {
            _Alignas(16) LatAotPcMapCompactV1 bad[4];
            memcpy(bad, valid, sizeof(bad));
            uint64_t text_size = limit;
            switch (rule) {
            case 0: bad[i].guest_rva = 0; break;
            case 1: bad[i].host_size = 0; break;
            case 2: bad[i].host_offset_begin = 9; break;
            case 3: text_size = (uint64_t)bad[i].host_offset_begin +
                                bad[i].host_size - 1; break;
            }
            prior = 10;
            rvas = (LatAotRvaBoundsV2){UINT64_MAX, 0};
            assert(!lat_aot_compact_pc_map_lsx(bad, 4, text_size, &prior,
                                               &rvas));
            assert(prior == 10 && rvas.first == UINT64_MAX && rvas.last == 0);
        }
    }
}
#endif

static void fill(unsigned char value, unsigned char output[32])
{
    memset(output, value, 32);
}

#ifdef LAT_AOT_PC_MAP_HAS_LASX
#include "pc-map-lasx.h"

static void test_split_pc_map_lasx(void)
{
    if (!(getauxval(AT_HWCAP) & (1UL << 5))) {
        return;
    }
    _Alignas(32) const LatAotPcMapHostV1 valid[] = {
        {10, 5, -8}, {15, 5, 0}, {20, 5, 24}, {25, 5, 0},
        {30, 5, 0}, {35, 5, 0}, {40, 5, 0}, {UINT32_MAX, 20, 0},
    };
    _Alignas(16) const uint32_t guest[] = {1, 2, 3, 4, 5, 6, 7, UINT32_MAX};
    uint64_t limit = (uint64_t)UINT32_MAX + 20;
    uint64_t prior = 10;
    LatAotRvaBoundsV2 bounds = {UINT64_MAX, 0};
    assert(lat_aot_split_pc_map_lasx(valid, guest, 8, limit, &prior, &bounds));
    assert(prior == limit && bounds.first == 1 && bounds.last == UINT32_MAX);
    for (size_t i = 0; i < 8; ++i) {
        for (unsigned fault = 0; fault < 4; ++fault) {
            _Alignas(32) LatAotPcMapHostV1 host[8];
            _Alignas(16) uint32_t rvas[8];
            memcpy(host, valid, sizeof(host));
            memcpy(rvas, guest, sizeof(rvas));
            uint64_t text_size = limit;
            switch (fault) {
            case 0: rvas[i] = 0; break;
            case 1: host[i].host_size = 0; break;
            case 2: --host[i].host_offset_begin; break;
            case 3: text_size = limit - 1; break;
            }
            /* The last record follows a gap, so use a real overlap there. */
            if (i == 7 && fault == 2) {
                host[i].host_offset_begin = 44;
            }
            prior = 10;
            bounds = (LatAotRvaBoundsV2){UINT64_MAX, 0};
            assert(!lat_aot_split_pc_map_lasx(host, rvas, 8, text_size,
                                               &prior, &bounds));
            assert(prior == 10 && bounds.first == UINT64_MAX && !bounds.last);
        }
    }
}
#endif

static void test_guest_range_coverage(const LatAotLoadedModuleV2 *loaded)
{
    const uint64_t bias = 0x400000;
    LatAotGuestRangeV2 ranges[] = {
        {bias + 0x1000, bias + 0x1800},
        {bias + 0x3000, bias + 0x3800},
    };
    assert(loaded->tb_rvas[0].first == 0x1000 &&
           loaded->tb_rvas[0].last == 0x1000);
    assert(loaded->pc_map_rvas[0].first == 0x1000 &&
           loaded->pc_map_rvas[0].last == 0x1000);
    assert(lat_aot_v2_module_check_guest_ranges(loaded, bias, ranges, 1, true)
           == LAT_AOT_GUEST_RANGES_COVERED);
    assert(lat_aot_v2_module_check_guest_ranges(loaded, bias, ranges, 1, false)
           == LAT_AOT_GUEST_RANGES_COVERED);
    assert(lat_aot_v2_module_check_guest_ranges(loaded, UINT64_MAX - 0xfff,
                                                ranges, 1, true)
           == LAT_AOT_TB_OUTSIDE_GUEST_RANGES);
    if (loaded->descriptor->module_flags & LAT_AOT_MODULE_SPLIT_PC_MAP) {
        const LatAotPcMapHostV1 *host =
            (const void *)loaded->descriptor->pc_map_begin;
        const uint32_t *rvas = (const void *)(host + 3);
        assert(lat_aot_pc_map_split_upper_bound(host, 3, 0) == 0);
        assert(lat_aot_pc_map_split_upper_bound(host, 3, 7) == 1);
        assert(lat_aot_pc_map_split_upper_bound(host, 3, 8) == 2);
        assert(lat_aot_pc_map_split_upper_bound(host, 3, 16) == 3);
        assert(rvas[2] == 0x1000 && host[0].stack_pointer_delta == -8 &&
               host[2].stack_pointer_delta == 24);
    }

    const LatAotTbV2 tbs[] = {{.guest_rva = 0x1000}, {.guest_rva = 0x3000}};
    const LatAotPcMapV2 maps[] = {{.guest_rva = 0x3000}, {.guest_rva = 0x1000}};
    const LatAotModuleV2 desc = {
        .tb_begin = tbs, .tb_end = tbs + 2,
        .pc_map_begin = maps, .pc_map_end = maps + 2,
    };
    const LatAotLoadedModuleV2 split = {
        .descriptor = &desc, .tb_rvas = {{0x1000, 0x1000}, {0x3000, 0x3000}},
        .pc_map_rvas = {{0x3000, 0x3000}, {0x1000, 0x1000}},
    };
    assert(lat_aot_v2_module_check_guest_ranges(&split, bias, ranges, 2, true)
           == LAT_AOT_GUEST_RANGES_COVERED);
    /* Both extremes are covered, but the interior PC map entry is not. */
    LatAotPcMapV2 gap_maps[2 * LAT_AOT_RVA_BOUND_BLOCKS + 1] = {
        {.guest_rva = 0x3000}, {.guest_rva = 0x2000}, {.guest_rva = 0x1000},
    };
    size_t n = sizeof(gap_maps) / sizeof(gap_maps[0]);
    for (size_t i = 3; i < n; ++i) {
        gap_maps[i].guest_rva = 0x1000;
    }
    LatAotModuleV2 gap_desc = desc;
    gap_desc.pc_map_begin = gap_maps;
    gap_desc.pc_map_end = gap_maps + n;
    LatAotLoadedModuleV2 gap = split;
    gap.descriptor = &gap_desc;
    gap.pc_map_rvas[0] = (LatAotRvaBoundsV2){0x1000, 0x3000};
    for (size_t i = 1; i < LAT_AOT_RVA_BOUND_BLOCKS; ++i) {
        gap.pc_map_rvas[i] = (LatAotRvaBoundsV2){0x1000, 0x1000};
    }
    assert(lat_aot_v2_module_check_guest_ranges(&gap, bias, ranges, 2, true)
           == LAT_AOT_PC_MAP_OUTSIDE_GUEST_RANGES);
    assert(lat_aot_v2_module_check_guest_ranges(&gap, bias, ranges, 2, false)
           == LAT_AOT_PC_MAP_OUTSIDE_GUEST_RANGES);
}

int main(int argc, char **argv)
{
#ifdef LAT_AOT_PC_MAP_HAS_LSX
    test_compact_pc_map_lsx();
#endif
#ifdef LAT_AOT_PC_MAP_HAS_LASX
    test_split_pc_map_lasx();
#endif
    int expect_reject = argc == 3 && !strcmp(argv[1], "--expect-reject");
    int expect_pc_reject =
        argc == 3 && !strcmp(argv[1], "--expect-pc-map-reject");
    int expect_tb_reject =
        argc == 3 && !strcmp(argv[1], "--expect-tb-reject");
    if (argc != 2 && !expect_reject && !expect_pc_reject &&
        !expect_tb_reject) {
        fprintf(stderr,
                "usage: %s [--expect-reject|--expect-pc-map-reject|"
                "--expect-tb-reject] "
                "AOT_MODULE\n", argv[0]);
        return 2;
    }
    if (lat_aot_runtime_abi_version() != LAT_AOT_V2_ABI_VERSION) {
        fprintf(stderr, "runtime ABI version mismatch\n");
        return 1;
    }
    LatAotExpectedV2 expected = {
        .available_features = LAT_AOT_V2_REQUIRED_BASE_FEATURES,
    };
    fill(0x11, expected.source_sha256);
    fill(0x22, expected.codegen_id);
    LatAotLoadedModuleV2 module;
    char error[256] = {0};
    const char *module_path = argv[
        expect_reject || expect_pc_reject || expect_tb_reject ? 2 : 1];
    int open_result = lat_aot_v2_module_open(module_path, &expected, &module,
                                             error, sizeof(error));
    if (expect_reject) {
        if (!open_result || !strstr(error, "descriptor")) {
            fprintf(stderr, "bad descriptor was not rejected: %s\n", error);
            return 1;
        }
        puts("test-aot-v2-loader-reject: PASS");
        return 0;
    }
    if (expect_pc_reject) {
        if (!open_result || !strstr(error, "PC map")) {
            fprintf(stderr, "bad PC map was not rejected: %s\n", error);
            return 1;
        }
        puts("test-aot-v2-loader-pc-map-reject: PASS");
        return 0;
    }
    if (expect_tb_reject) {
        if (!open_result || !strstr(error, "TB")) {
            fprintf(stderr, "bad TB table was not rejected: %s\n", error);
            return 1;
        }
        puts("test-aot-v2-loader-tb-reject: PASS");
        return 0;
    }
    if (open_result) {
        fprintf(stderr, "cannot load fixture: %s\n", error);
        return 1;
    }
    if (module.backing_fd < 0 || fcntl(module.backing_fd, F_GETFD) < 0) {
        fprintf(stderr, "validated module backing fd was not retained\n");
        return 1;
    }
    test_guest_range_coverage(&module);

    LatAotRegistryV2 registry;
    if (lat_aot_v2_registry_init(&registry)) {
        perror("registry init");
        return 1;
    }
    LatAotModuleInstanceV2 first = {
        .module = &module,
        .guest_load_bias = 0x400000,
        .guest_begin = 0x400000,
        .guest_end = 0x500000,
    };
    LatAotModuleInstanceV2 second = {
        .module = &module,
        .guest_load_bias = 0x700000,
        .guest_begin = 0x700000,
        .guest_end = 0x800000,
    };
    if (lat_aot_v2_registry_register(&registry, &first) ||
        lat_aot_v2_registry_register(&registry, &second)) {
        perror("registry register");
        return 1;
    }
    LatAotTargetV2 target;
    if (lat_aot_v2_registry_lookup(&registry, 0x401000,
                                   LAT_AOT_TB_CODE64 |
                                   LAT_AOT_TB_PARALLEL, &target) ||
        target.instance != &first) {
        fprintf(stderr, "first module instance lookup failed\n");
        return 1;
    }
    uint64_t (*entry)(void) = (uint64_t (*)(void))target.host_address;
    if (entry() != 42) {
        fprintf(stderr, "fixture TB returned the wrong result\n");
        return 1;
    }
    lat_aot_v2_registry_target_release(&target);
    if (lat_aot_v2_registry_lookup(&registry, 0x701000,
                                   LAT_AOT_TB_CODE64 |
                                   LAT_AOT_TB_PARALLEL, &target) ||
        target.instance != &second) {
        fprintf(stderr, "second module instance lookup failed\n");
        return 1;
    }
    lat_aot_v2_registry_target_release(&target);
    if (lat_aot_v2_registry_deactivate(&registry, &first) ||
        lat_aot_v2_registry_lookup(&registry, 0x401000,
                                   LAT_AOT_TB_CODE64 |
                                   LAT_AOT_TB_PARALLEL, &target) == 0) {
        fprintf(stderr, "multiple instance or deactivation test failed\n");
        return 1;
    }
    lat_aot_v2_registry_destroy(&registry);
    puts("test-aot-v2-loader: PASS");
    return 0;
}
