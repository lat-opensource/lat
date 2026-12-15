#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "module-loader.h"

#include "elf-validate.h"

#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(LAT_AOT_PC_MAP_HAS_LSX) || defined(LAT_AOT_PC_MAP_HAS_LASX)
#include <sys/auxv.h>
#endif
#ifdef LAT_AOT_PC_MAP_HAS_LSX
#include "pc-map-lsx.h"

static bool compact_pc_map_can_use_lsx(uintptr_t address)
{
    /* Linux LoongArch HWCAP_LOONGARCH_UAL and HWCAP_LOONGARCH_LSX. */
    const unsigned long ual = 1UL << 2, lsx = 1UL << 4;
    unsigned long hwcap = getauxval(AT_HWCAP);
    return (hwcap & lsx) && ((hwcap & ual) || address % 16 == 0);
}
#endif
#ifdef LAT_AOT_PC_MAP_HAS_LASX
#include "pc-map-lasx.h"

static bool split_pc_map_can_use_lasx(void)
{
    /* Block starts are not necessarily vector aligned. */
    const unsigned long required = (1UL << 2) | (1UL << 4) | (1UL << 5);
    return (getauxval(AT_HWCAP) & required) == required;
}
#endif

static int fail(char *error, size_t error_size, const char *format, ...)
{
    if (error && error_size) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(error, error_size, format, arguments);
        va_end(arguments);
    }
    return -1;
}

static size_t rva_block_size(size_t count)
{
    return count / LAT_AOT_RVA_BOUND_BLOCKS +
        (count % LAT_AOT_RVA_BOUND_BLOCKS != 0);
}

static uint64_t table_rva(const void *table, size_t stride, size_t i)
{
    _Static_assert(offsetof(LatAotTbV2, guest_rva) == 0 &&
                   offsetof(LatAotTbCompactV1, guest_rva) == 0 &&
                   offsetof(LatAotPcMapV2, guest_rva) == 0 &&
                   offsetof(LatAotPcMapCompactV1, guest_rva) == 0,
                   "all RVA table formats start with the guest RVA");
    uint64_t rva;
    memcpy(&rva, (const unsigned char *)table + stride * i, sizeof(rva));
    return rva;
}

static bool verified_tb_matches_mapping(const LatAotVerifiedTbRangeV2 *verified,
                                        const Elf64_Phdr *phdrs, size_t phnum,
                                        uintptr_t base, uintptr_t begin,
                                        uintptr_t end, uint64_t text_size,
                                        uint64_t module_flags)
{
    if (!verified || !verified->size || begin < base || end <= begin ||
        end - begin != verified->size || text_size != verified->text_size ||
        module_flags != verified->module_flags) {
        return false;
    }
    long pagesize = sysconf(_SC_PAGESIZE);
    if (pagesize <= 0 || (pagesize & (pagesize - 1))) {
        return false;
    }
    uint64_t mask = pagesize - 1;
    if (base & mask) {
        return false;
    }
    uint64_t vaddr = begin - base;
    uint64_t first_page = vaddr & ~mask;
    uint64_t page_last_byte = (end - base - 1) | mask;
    bool header_at_base = false;
    bool matched = false;
    for (size_t i = 0; i < phnum; ++i) {
        const Elf64_Phdr *load = &phdrs[i];
        if (load->p_type != PT_LOAD || !load->p_memsz) {
            continue;
        }
        if (!load->p_vaddr && !load->p_offset &&
            load->p_filesz >= sizeof(Elf64_Ehdr)) {
            header_at_base = true;
        }
        if (load->p_memsz > UINT64_MAX - load->p_vaddr) {
            return false;
        }
        if (load->p_vaddr > page_last_byte ||
            load->p_vaddr + load->p_memsz <= first_page) {
            continue;
        }
        /* The validated ELF cannot relocate these bytes: no other segment
         * overlaps the pages, and this segment is file-backed and read-only.
         */
        if (matched || (load->p_flags & (PF_R | PF_W)) != PF_R ||
            ((load->p_vaddr ^ load->p_offset) & mask) || vaddr < load->p_vaddr) {
            return false;
        }
        uint64_t delta = vaddr - load->p_vaddr;
        if (delta > load->p_filesz || verified->size > load->p_filesz - delta ||
            verified->file_offset < load->p_offset ||
            verified->file_offset - load->p_offset != delta) {
            return false;
        }
        matched = true;
    }
    return matched && header_at_base;
}

static int validate_tb_table(uintptr_t tb_begin, size_t tb_count,
                             size_t tb_entry_size, bool compact,
                             uint64_t text_size, uint32_t flags,
                             char *error, size_t error_size)
{
    uint64_t previous_rva = 0;
    for (size_t i = 0; i < tb_count; ++i) {
        LatAotTbV2 tb;
        if (compact) {
            const LatAotTbCompactV1 *record = (const void *)tb_begin;
            tb = (LatAotTbV2) {
                .guest_rva = record[i].guest_rva,
                .host_offset = record[i].host_offset,
                .host_size = record[i].host_size,
                .flags = record[i].flags,
            };
        } else {
            memcpy(&tb, (const void *)(tb_begin + i * tb_entry_size), sizeof(tb));
        }
        if (!tb.host_size || tb.host_offset >= text_size ||
            tb.host_size > text_size - tb.host_offset ||
            tb.flags != flags ||
            (i && tb.guest_rva <= previous_rva)) {
            return fail(error, error_size,
                        "AOT TB entry %zu is invalid or unordered", i);
        }
        previous_rva = tb.guest_rva;
    }
    return 0;
}

static int descriptor_matches_note(const LatAotModuleV2 *descriptor,
                                   const LatAotNoteV2 *note,
                                   const LatAotVerifiedTbRangeV2 *verified_tb,
                                   LatAotLoadedModuleV2 *module,
                                   char *error, size_t error_size)
{
    if (!descriptor || !lat_aot_v2_magic_valid(descriptor->magic) ||
        descriptor->abi_version != LAT_AOT_V2_ABI_VERSION ||
        descriptor->struct_size != sizeof(*descriptor)) {
        return fail(error, error_size, "AOT descriptor ABI is invalid");
    }
    if (descriptor->module_flags != note->module_flags ||
        descriptor->required_features != note->required_features ||
        memcmp(descriptor->source_sha256, note->source_sha256,
               sizeof(note->source_sha256)) ||
        memcmp(descriptor->codegen_id, note->codegen_id,
               sizeof(note->codegen_id)) ||
        memcmp(descriptor->tbset_digest, note->tbset_digest,
               sizeof(note->tbset_digest))) {
        return fail(error, error_size,
                    "AOT descriptor does not match its ELF note");
    }
    Dl_info info;
    if (!dladdr(descriptor, &info) || !info.dli_fbase) {
        return fail(error, error_size, "cannot locate the loaded AOT ELF");
    }
    const unsigned char *base = info.dli_fbase;
    const Elf64_Ehdr *header = (const void *)base;
    if (memcmp(header->e_ident, ELFMAG, SELFMAG) ||
        header->e_phentsize != sizeof(Elf64_Phdr) || !header->e_phnum) {
        return fail(error, error_size, "loaded AOT ELF header is invalid");
    }
    const Elf64_Phdr *phdrs = (const void *)(base + header->e_phoff);
    uintptr_t text_begin = (uintptr_t)descriptor->text_begin;
    uintptr_t text_end = (uintptr_t)descriptor->text_end;
    uintptr_t tb_begin = (uintptr_t)descriptor->tb_begin;
    uintptr_t tb_end = (uintptr_t)descriptor->tb_end;
    uintptr_t pc_begin = (uintptr_t)descriptor->pc_map_begin;
    uintptr_t pc_end = (uintptr_t)descriptor->pc_map_end;
    uintptr_t slot_begin = (uintptr_t)descriptor->guest_slot_begin;
    uintptr_t slot_end = (uintptr_t)descriptor->guest_slot_end;
    const int compact_pc_map = descriptor->module_flags &
        LAT_AOT_MODULE_COMPACT_PC_MAP;
    const bool split_pc_map = descriptor->module_flags &
        LAT_AOT_MODULE_SPLIT_PC_MAP;
    const int compact_tb_table = descriptor->module_flags &
        LAT_AOT_MODULE_COMPACT_TB_TABLE;
    const size_t tb_entry_size = compact_tb_table ?
        sizeof(LatAotTbCompactV1) : sizeof(LatAotTbV2);
    const size_t pc_entry_size = lat_aot_pc_map_entry_size(descriptor->module_flags);
    if (!text_begin || text_end <= text_begin || !tb_begin || tb_end < tb_begin ||
        (tb_end - tb_begin) % tb_entry_size || pc_end < pc_begin ||
        !pc_entry_size || (pc_end - pc_begin) % pc_entry_size ||
        (split_pc_map && pc_begin % 8) || slot_end < slot_begin ||
        (slot_end - slot_begin) % sizeof(LatAotGuestSlotV2)) {
        return fail(error, error_size, "AOT descriptor ranges are invalid");
    }
    int text_ok = 0;
    int tb_ok = 0;
    int pc_ok = pc_begin == pc_end;
    int slot_ok = slot_begin == slot_end;
    for (size_t i = 0; i < header->e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) {
            continue;
        }
        uintptr_t begin = (uintptr_t)base + phdrs[i].p_vaddr;
        uintptr_t end = begin + phdrs[i].p_memsz;
        if (end < begin) {
            return fail(error, error_size, "loaded AOT segment overflows");
        }
        if (text_begin >= begin && text_end <= end &&
            (phdrs[i].p_flags & (PF_R | PF_W | PF_X)) == (PF_R | PF_X)) {
            text_ok = 1;
        }
        if (tb_begin >= begin && tb_end <= end &&
            (phdrs[i].p_flags & PF_R) && !(phdrs[i].p_flags & PF_W)) {
            tb_ok = 1;
        }
        if (pc_begin >= begin && pc_end <= end &&
            (phdrs[i].p_flags & PF_R) && !(phdrs[i].p_flags & PF_W)) {
            pc_ok = 1;
        }
        if (slot_begin >= begin && slot_end <= end &&
            (phdrs[i].p_flags & PF_R) && !(phdrs[i].p_flags & PF_W)) {
            slot_ok = 1;
        }
    }
    if (!text_ok || !tb_ok || !pc_ok || !slot_ok) {
        return fail(error, error_size,
                    "AOT descriptor points outside permitted segments");
    }
    uint64_t text_size = text_end - text_begin;
    size_t tb_count = (tb_end - tb_begin) / tb_entry_size;
    if (!verified_tb_matches_mapping(verified_tb, phdrs, header->e_phnum,
                                     (uintptr_t)base, tb_begin, tb_end,
                                     text_size, descriptor->module_flags) &&
        validate_tb_table(tb_begin, tb_count, tb_entry_size, compact_tb_table,
                          text_size, lat_aot_module_tb_flags(descriptor->module_flags),
                          error, error_size)) {
        return -1;
    }
    /* The validated TB table is sorted by guest RVA. */
    size_t tb_block_size = rva_block_size(tb_count);
    for (size_t begin = 0, block = 0; begin < tb_count; ++block) {
        size_t end = begin + (tb_count - begin < tb_block_size ?
                             tb_count - begin : tb_block_size);
        module->tb_rvas[block] = (LatAotRvaBoundsV2) {
            table_rva((const void *)tb_begin, tb_entry_size, begin),
            table_rva((const void *)tb_begin, tb_entry_size, end - 1),
        };
        begin = end;
    }
    size_t pc_count = (pc_end - pc_begin) / pc_entry_size;
    size_t pc_block_size = rva_block_size(pc_count);
#ifdef LAT_AOT_PC_MAP_HAS_LSX
    bool use_lsx = compact_pc_map && pc_block_size >= 2 &&
        compact_pc_map_can_use_lsx(pc_begin);
#endif
#ifdef LAT_AOT_PC_MAP_HAS_LASX
    bool use_lasx = split_pc_map && pc_block_size >= 4 &&
        split_pc_map_can_use_lasx();
#endif
    uint64_t previous_host_end = 0;
    for (size_t begin = 0, block = 0; begin < pc_count; ++block) {
        size_t end = begin + (pc_count - begin < pc_block_size ?
                             pc_count - begin : pc_block_size);
        LatAotRvaBoundsV2 pc_rvas = { .first = UINT64_MAX };
        if (split_pc_map) {
            const LatAotPcMapHostV1 *host = (const void *)pc_begin;
            const uint32_t *rvas = (const void *)(host + pc_count);
            size_t i = begin;
#ifdef LAT_AOT_PC_MAP_HAS_LASX
            size_t vector_count = (end - begin) & ~(size_t)3;
            /* Rescan failed blocks so diagnostics identify the first bad entry. */
            if (use_lasx && vector_count &&
                lat_aot_split_pc_map_lasx(host + begin, rvas + begin,
                                          vector_count, text_size,
                                          &previous_host_end, &pc_rvas)) {
                i += vector_count;
            }
#endif
            for (; i < end; ++i) {
                uint64_t host_end = (uint64_t)host[i].host_offset_begin +
                                    host[i].host_size;
                uint64_t rva = rvas[i];
                if (!rva || !host[i].host_size || host_end > text_size ||
                    previous_host_end > host[i].host_offset_begin) {
                    return fail(error, error_size,
                                "AOT split PC map entry %zu is invalid", i);
                }
                previous_host_end = host_end;
                pc_rvas.first = rva < pc_rvas.first ? rva : pc_rvas.first;
                pc_rvas.last = rva > pc_rvas.last ? rva : pc_rvas.last;
            }
        } else if (compact_pc_map) {
            const LatAotPcMapCompactV1 *maps = (const void *)pc_begin;
            size_t i = begin;
#ifdef LAT_AOT_PC_MAP_HAS_LSX
            size_t paired = (end - begin) & ~(size_t)1;
            /* Rescan failed blocks to report the first invalid entry. */
            if (use_lsx && paired &&
                lat_aot_compact_pc_map_lsx(maps + begin, paired, text_size,
                                           &previous_host_end, &pc_rvas)) {
                i += paired;
            }
#endif
            for (; i < end; ++i) {
                const LatAotPcMapCompactV1 *map = &maps[i];
                uint64_t host_end = (uint64_t)map->host_offset_begin +
                                    map->host_size;
                uint64_t rva = map->guest_rva;
                if (!rva || !map->host_size || host_end > text_size ||
                    previous_host_end > map->host_offset_begin) {
                    return fail(error, error_size,
                                "AOT compact PC map entry %zu is invalid", i);
                }
                previous_host_end = host_end;
                pc_rvas.first = rva < pc_rvas.first ? rva : pc_rvas.first;
                pc_rvas.last = rva > pc_rvas.last ? rva : pc_rvas.last;
            }
        } else {
            const uint32_t known_flags = LAT_AOT_PC_MAP_DYNAMIC_STATE |
                LAT_AOT_PC_MAP_STACK_POINTER_DELTA;
            for (size_t i = begin; i < end; ++i) {
                const LatAotPcMapV2 *map = &descriptor->pc_map_begin[i];
                const int has_stack_delta = map->flags &
                    LAT_AOT_PC_MAP_STACK_POINTER_DELTA;
                uint64_t rva = map->guest_rva;
                if (!rva ||
                    map->host_offset_begin >= map->host_offset_end ||
                    map->host_offset_end > text_size ||
                    !(map->flags & LAT_AOT_PC_MAP_DYNAMIC_STATE) ||
                    (map->flags & ~known_flags) ||
                    (!!map->state_record_offset != !!has_stack_delta) ||
                    previous_host_end > map->host_offset_begin) {
                    return fail(error, error_size,
                                "AOT PC map entry %zu is invalid", i);
                }
                previous_host_end = map->host_offset_end;
                pc_rvas.first = rva < pc_rvas.first ? rva : pc_rvas.first;
                pc_rvas.last = rva > pc_rvas.last ? rva : pc_rvas.last;
            }
        }
        module->pc_map_rvas[block] = pc_rvas;
        begin = end;
    }
    size_t slot_count = (slot_end - slot_begin) / sizeof(LatAotGuestSlotV2);
    int two_level = !!(descriptor->module_flags &
                       LAT_AOT_MODULE_TWO_LEVEL_GUEST_SLOTS);
    int three_level = !!(descriptor->module_flags &
                         LAT_AOT_MODULE_THREE_LEVEL_GUEST_SLOTS);
    if (two_level && three_level) {
        return fail(error, error_size,
                    "AOT guest slot table has conflicting formats");
    }
    size_t slot_limit = three_level ? LAT_AOT_V2_GUEST_ADDRESS_LIMIT :
        (two_level ? LAT_AOT_V2_TWO_LEVEL_GUEST_ADDRESS_LIMIT :
                     LAT_AOT_V2_CONTEXT_GUEST_SLOT_LIMIT);
    if (slot_count > slot_limit) {
        return fail(error, error_size, "AOT guest slot table is too large");
    }
    for (size_t i = 0; i < slot_count; i++) {
        const LatAotGuestSlotV2 *slot = &descriptor->guest_slot_begin[i];
        size_t page = i / LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT;
        size_t root = three_level ?
            page / LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT : page;
        size_t middle = page % LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT;
        int32_t expected_fp_offset = (two_level || three_level) ?
            -(int32_t)((root + 1) * 8) : -(int32_t)((i + 1) * 8);
        uint32_t expected_page_offset = three_level ?
            (uint32_t)((middle * 8) << 16) |
                (uint32_t)((i % LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT) * 8) :
            (two_level ?
                (i % LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT) * 8 : 0);
        if (slot->reserved != expected_page_offset ||
            slot->fp_offset != expected_fp_offset) {
            return fail(error, error_size, "AOT guest slot table is invalid");
        }
    }
    if (!(descriptor->module_flags & (LAT_AOT_MODULE_SYNTHETIC_FIXTURE |
                                      LAT_AOT_MODULE_M1_TEST_ONLY)) &&
        (!(descriptor->module_flags & LAT_AOT_MODULE_PRECISE_PC_MAP) ||
         pc_begin == pc_end)) {
        return fail(error, error_size, "AOT precise PC map is empty");
    }
    return 0;
}

static bool range_covers_bounds(const LatAotGuestRangeV2 *ranges, size_t count,
                                uint64_t bias, LatAotRvaBoundsV2 bounds)
{
    if (bounds.last > UINT64_MAX - bias) {
        return false;
    }
    uint64_t first = bias + bounds.first;
    uint64_t last = bias + bounds.last;
    for (size_t i = 0; i < count; ++i) {
        if (first >= ranges[i].begin && last < ranges[i].end) {
            return true;
        }
    }
    return false;
}

LatAotModuleGuestCoverageV2 lat_aot_v2_module_check_guest_ranges(
    const LatAotLoadedModuleV2 *module, uint64_t bias,
    const LatAotGuestRangeV2 *ranges, size_t count, bool use_verified_bounds)
{
    const LatAotModuleV2 *desc = module->descriptor;
    const bool split_pc_map = desc->module_flags & LAT_AOT_MODULE_SPLIT_PC_MAP;
    const size_t pc_stride = lat_aot_pc_map_entry_size(desc->module_flags);
    const struct {
        const void *table;
        const void *end;
        size_t stride;
        const LatAotRvaBoundsV2 *bounds;
        LatAotModuleGuestCoverageV2 failure;
    } tables[] = {
        {desc->tb_begin, desc->tb_end,
         (desc->module_flags & LAT_AOT_MODULE_COMPACT_TB_TABLE) ?
             sizeof(LatAotTbCompactV1) : sizeof(LatAotTbV2),
         module->tb_rvas, LAT_AOT_TB_OUTSIDE_GUEST_RANGES},
        {desc->pc_map_begin, desc->pc_map_end, pc_stride,
         module->pc_map_rvas, LAT_AOT_PC_MAP_OUTSIDE_GUEST_RANGES},
    };
    if (!pc_stride) {
        return LAT_AOT_PC_MAP_OUTSIDE_GUEST_RANGES;
    }
    for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]); ++t) {
        size_t entries = ((uintptr_t)tables[t].end -
                          (uintptr_t)tables[t].table) / tables[t].stride;
        const uint32_t *split_rvas = t == 1 && split_pc_map && entries ?
            (const void *)((const LatAotPcMapHostV1 *)tables[t].table + entries) :
            NULL;
        size_t block_size = use_verified_bounds ? rva_block_size(entries) :
                                                entries;
        for (size_t begin = 0, block = 0; begin < entries; ++block) {
            size_t end = begin + (entries - begin < block_size ?
                                 entries - begin : block_size);
            /* Extrema across a gap cannot prove that every entry is mapped. */
            if (!use_verified_bounds ||
                !range_covers_bounds(ranges, count, bias,
                                     tables[t].bounds[block])) {
                for (size_t i = begin; i < end; ++i) {
                    uint64_t rva = split_rvas ? split_rvas[i] :
                        table_rva(tables[t].table, tables[t].stride, i);
                    if (!range_covers_bounds(ranges, count, bias,
                                             (LatAotRvaBoundsV2){rva, rva})) {
                        return tables[t].failure;
                    }
                }
            }
            begin = end;
        }
    }
    return LAT_AOT_GUEST_RANGES_COVERED;
}

static const void *read_only_module_object(void *handle,
    const LatAotModuleV2 *descriptor, const char *name, size_t size,
    size_t alignment);

int lat_aot_v2_module_open_verified_tb_fd(
    int fd, const LatAotExpectedV2 *expected,
    const LatAotVerifiedTbRangeV2 *verified_tb, LatAotLoadedModuleV2 *module,
    char *error, size_t error_size)
{
    if (fd < 0 || !expected || !module) {
        if (fd >= 0) close(fd);
        errno = EINVAL;
        return fail(error, error_size, "invalid AOT module arguments");
    }
    memset(module, 0, sizeof(*module));
    module->backing_fd = -1;
    LatAotNoteV2 note;
    if (lat_aot_v2_elf_validate_fd(fd, expected, &note,
                                   error, error_size)) {
        close(fd);
        return -1;
    }
    char fd_path[64];
    int length = snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", fd);
    if (length < 0 || (size_t)length >= sizeof(fd_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return fail(error, error_size, "AOT module fd path is too long");
    }
    dlerror();
    void *handle = dlopen(fd_path, RTLD_NOW | RTLD_LOCAL);
    const char *dl_error = dlerror();
    if (!handle) {
        close(fd);
        return fail(error, error_size, "cannot load AOT module: %s",
                    dl_error ? dl_error : "unknown dlopen failure");
    }
    dlerror();
    const LatAotModuleV2 *descriptor =
        dlsym(handle, LAT_AOT_V2_DESCRIPTOR_SYMBOL);
    dl_error = dlerror();
    if (dl_error || descriptor_matches_note(descriptor, &note, verified_tb,
                                            module, error, error_size)) {
        if (dl_error) {
            fail(error, error_size, "cannot resolve AOT descriptor: %s",
                 dl_error);
        }
        dlclose(handle);
        close(fd);
        return -1;
    }
    if (note.module_flags & LAT_AOT_MODULE_PE32_PARTIAL_REBASE) {
        size_t entry_size = note.module_flags & LAT_AOT_MODULE_COMPACT_TB_TABLE ?
            sizeof(LatAotTbCompactV1) : sizeof(LatAotTbV2);
        size_t count = ((uintptr_t)descriptor->tb_end -
                        (uintptr_t)descriptor->tb_begin) / entry_size;
        const uint8_t *mask = read_only_module_object(handle, descriptor,
            LAT_AOT_V2_PE32_REBASE_SYMBOL, count, 1);
        bool any = false;
        bool valid = mask != NULL;
        for (size_t i = 0; valid && i < count; i++) {
            valid = mask[i] <= 1;
            any |= mask[i] == 1;
        }
        if (!valid || !any) {
            dlclose(handle);
            close(fd);
            return fail(error, error_size, "invalid read-only PE32 rebase table");
        }
        module->pe32_rebase_tbs = mask;
    }
    module->dl_handle = handle;
    module->backing_fd = fd;
    module->descriptor = descriptor;
    module->note = note;
    return 0;
}

int lat_aot_v2_module_open_fd(int fd, const LatAotExpectedV2 *expected,
                             LatAotLoadedModuleV2 *module,
                             char *error, size_t error_size)
{
    return lat_aot_v2_module_open_verified_tb_fd(fd, expected, NULL, module,
                                                error, error_size);
}

static const void *read_only_module_object(void *handle,
    const LatAotModuleV2 *descriptor, const char *name, size_t size,
    size_t alignment)
{
    const void *object = dlsym(handle, name);
    Dl_info symbol_info, module_info;
    void *extra = NULL;
    if (!object || !size || (uintptr_t)object % alignment ||
        !dladdr1(object, &symbol_info, &extra, RTLD_DL_SYMENT) || !extra ||
        !dladdr(descriptor, &module_info) || symbol_info.dli_saddr != object ||
        symbol_info.dli_fbase != module_info.dli_fbase) {
        return NULL;
    }
    const Elf64_Sym *symbol = extra;
    if (ELF64_ST_TYPE(symbol->st_info) != STT_OBJECT || symbol->st_size != size) {
        return NULL;
    }

    /* The module ELF header was validated before resolving the descriptor. */
    const unsigned char *base = module_info.dli_fbase;
    const Elf64_Ehdr *header = (const void *)base;
    const Elf64_Phdr *phdrs = (const void *)(base + header->e_phoff);
    uintptr_t address = (uintptr_t)object;
    for (size_t i = 0; i < header->e_phnum; i++) {
        const Elf64_Phdr *phdr = &phdrs[i];
        if (phdr->p_type != PT_LOAD ||
            (phdr->p_flags & (PF_R | PF_W | PF_X)) != PF_R ||
            phdr->p_vaddr > UINTPTR_MAX - (uintptr_t)base) {
            continue;
        }
        uintptr_t begin = (uintptr_t)base + phdr->p_vaddr;
        if (address >= begin && phdr->p_filesz >= size &&
            address - begin <= phdr->p_filesz - size) {
            return object;
        }
    }
    return NULL;
}

const LatAotPeConfigV2 *lat_aot_v2_module_pe_config(
    const LatAotLoadedModuleV2 *module)
{
    return read_only_module_object(module->dl_handle, module->descriptor,
        LAT_AOT_V2_PE_CONFIG_SYMBOL, sizeof(LatAotPeConfigV2), _Alignof(LatAotPeConfigV2));
}

int lat_aot_v2_module_open(const char *path,
                           const LatAotExpectedV2 *expected,
                           LatAotLoadedModuleV2 *module,
                           char *error, size_t error_size)
{
    if (!path || !expected || !module) {
        errno = EINVAL;
        return fail(error, error_size, "invalid AOT module arguments");
    }
    memset(module, 0, sizeof(*module));
    module->backing_fd = -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return fail(error, error_size, "cannot open AOT module: %s",
                    strerror(errno));
    }
    return lat_aot_v2_module_open_fd(fd, expected, module, error, error_size);
}
