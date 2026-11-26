#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "tbset.h"
#include "cfg_decoder.h"
#include "elf_image.h"
#include "lat-tb-key-set.h"
#include "lat-aot-v2.h"
#include "pe-image.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef STT_GNU_IFUNC
#define STT_GNU_IFUNC 10
#endif

typedef struct TbTemplateIndex {
    uint64_t pc;
    uint32_t flags;
    size_t index;
} TbTemplateIndex;

static int compare_template_index(const void *left, const void *right)
{
    const TbTemplateIndex *a = left;
    const TbTemplateIndex *b = right;

    if (a->pc != b->pc) {
        return a->pc < b->pc ? -1 : 1;
    }
    return (a->index > b->index) - (a->index < b->index);
}

static void sort_template_indices(TbTemplateIndex *templates, size_t count)
{
    if (count < 4096) {
        qsort(templates, count, sizeof(*templates), compare_template_index);
        return;
    }

    TbTemplateIndex *scratch = malloc(count * sizeof(*scratch));
    size_t *offsets = calloc(1U << 16, sizeof(*offsets));
    if (!scratch || !offsets) {
        free(offsets);
        free(scratch);
        qsort(templates, count, sizeof(*templates), compare_template_index);
        return;
    }

    TbTemplateIndex *source = templates;
    TbTemplateIndex *destination = scratch;
    for (unsigned int shift = 0; shift < 64; shift += 16) {
        size_t next = 0;

        memset(offsets, 0, (1U << 16) * sizeof(*offsets));
        for (size_t i = 0; i < count; i++) {
            offsets[(source[i].pc >> shift) & 0xffff]++;
        }
        for (size_t bucket = 0; bucket < (1U << 16); bucket++) {
            size_t bucket_count = offsets[bucket];
            offsets[bucket] = next;
            next += bucket_count;
        }
        for (size_t i = 0; i < count; i++) {
            size_t bucket = (source[i].pc >> shift) & 0xffff;
            destination[offsets[bucket]++] = source[i];
        }
        TbTemplateIndex *swap = source;
        source = destination;
        destination = swap;
    }

    free(offsets);
    free(scratch);
}

static size_t template_lower_bound(const TbTemplateIndex *templates,
                                   size_t count, uint64_t pc)
{
    size_t low = 0;
    size_t high = count;

    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (templates[middle].pc < pc) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

static void template_lookup(const TbTemplateIndex *templates, size_t count,
                            uint64_t pc, uint32_t flags,
                            size_t *same_pc, size_t *exact)
{
    size_t position = template_lower_bound(templates, count, pc);

    *same_pc = SIZE_MAX;
    *exact = SIZE_MAX;
    for (; position < count && templates[position].pc == pc; position++) {
        if (*same_pc == SIZE_MAX) {
            *same_pc = templates[position].index;
        }
        if (templates[position].flags == flags) {
            *exact = templates[position].index;
        }
    }
}

static int fail(char *error, size_t size, const char *message)
{
    if (error && size) snprintf(error, size, "%s", message);
    return -1;
}

static bool source_is_pe(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    bool result = fd >= 0 && lat_pe_image_has_magic_fd_v2(fd);
    if (fd >= 0) close(fd);
    return result;
}

int latc_tbset_source_flags(const char *source, uint32_t *flags,
                            char *error, size_t error_size)
{
    int fd = open(source, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail(error, error_size, "cannot open TB key source");
    *flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;
    int result = 0;
    if (lat_pe_image_has_magic_fd_v2(fd)) {
        LatPeImageV2 image;
        result = lat_pe_image_read_x86_fd_v2(fd, &image, error, error_size);
        if (!result && image.machine == LAT_PE_MACHINE_I386) {
            *flags = LAT_AOT_TB_PARALLEL;
        }
    }
    close(fd);
    return result;
}

static bool static_tb_requires_avx512(const ElfFile *elf, uint64_t pc)
{
    unsigned section;
    uint64_t offset;
    if (!elf_find_exec_section_for_range(elf, pc, 1, &section) ||
        !elf_function_file_offset(elf, pc, 1, section, &offset)) {
        return false;
    }
    size_t available = elf->sh[section].sh_size -
                       (pc - elf->sh[section].sh_addr);
    if (offset > elf->size || available > elf->size - offset) {
        return false;
    }
    size_t cursor = 0;
    for (unsigned n = 0; n < 254 && cursor < available; n++) {
        Insn in = cfg_decode_insn(elf->data + offset, available, pc, cursor);
        if (!in.len || in.len > available - cursor) {
            break;
        }
        if (cfg_insn_requires_avx512(elf->data + offset + cursor, in.len)) {
            return true;
        }
        cursor += in.len;
        if (in.kind != INSN_NORMAL) {
            break;
        }
    }
    return false;
}

static void exclude_unsupported_static(const char *path, CfgProgram *program)
{
    ElfFile elf;
    elf_load(path, &elf);
    size_t excluded = 0;
    for (size_t i = 0; i < program->tb_count; i++) {
        CfgTb *tb = &program->tbs[i];
        if (tb->selected && !tb->observed &&
            static_tb_requires_avx512(&elf, tb->start)) {
            tb->selected = false;
            excluded++;
        }
    }
    elf_free(&elf);
    if (excluded) {
        fprintf(stderr, "latc: static candidates excluded=%zu reason=build-disabled-avx512\n",
                excluded);
    }
}

void latc_tbset_filter_static_keys(const char *source, uint64_t base,
                                    LatTbKey *keys, size_t *count)
{
    ElfFile elf;
    elf_load(source, &elf);
    size_t output = 0;
    for (size_t i = 0; i < *count; i++) {
        if (!static_tb_requires_avx512(&elf, base + keys[i].guest_rva))
            keys[output++] = keys[i];
    }
    elf_free(&elf);
    *count = output;
}

static int source_identity(const char *path, uint8_t digest[32],
                           uint64_t *base, LatPeImageV2 *pe,
                           char *error, size_t error_size)
{
    if (pe) pe->section_count = 0;
    if (source_is_pe(path)) {
        g_autofree gchar *contents = NULL;
        gsize size = 0;
        if (!pe) {
            return fail(error, error_size,
                        "PE compilation requires an explicit exact TB set");
        }
        if (!g_file_get_contents(path, &contents, &size, NULL)) {
            return fail(error, error_size, "cannot read PE source");
        }
        if (lat_pe_image_parse_x86_v2(contents, size, pe, error, error_size)) {
            return -1;
        }
        LatFileDigest *sum = lat_file_digest_new();
        lat_file_digest_update(sum, (const guchar *)contents, size);
        gsize digest_size = 32;
        lat_file_digest_get(sum, digest, &digest_size);
        lat_file_digest_free(sum);
        *base = pe->preferred_base;
        return digest_size == 32 ? 0 : -1;
    }
    const char *trusted_digest = getenv("LATC_TRUSTED_SOURCE_BLAKE3_256");
    bool digest_supplied = trusted_digest && strlen(trusted_digest) == 64;
    for (size_t i = 0; digest_supplied && i < 32; i++) {
        int high = g_ascii_xdigit_value(trusted_digest[i * 2]);
        int low = g_ascii_xdigit_value(trusted_digest[i * 2 + 1]);
        if (high < 0 || low < 0) {
            digest_supplied = false;
        } else {
            digest[i] = (uint8_t)((high << 4) | low);
        }
    }
    if (digest_supplied) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        Elf64_Ehdr header;
        struct stat status;
        if (fd < 0 || fstat(fd, &status) || status.st_size < 0 ||
            pread(fd, &header, sizeof(header), 0) != sizeof(header) ||
            memcmp(header.e_ident, ELFMAG, SELFMAG) ||
            header.e_ident[EI_CLASS] != ELFCLASS64 ||
            header.e_ident[EI_DATA] != ELFDATA2LSB ||
            header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
            header.e_phoff > (uint64_t)status.st_size ||
            header.e_phnum > ((uint64_t)status.st_size - header.e_phoff) /
                             sizeof(Elf64_Phdr)) {
            if (fd >= 0) close(fd);
            goto malformed_trusted;
        }
        uint64_t result = UINT64_MAX;
        for (uint16_t i = 0; i < header.e_phnum; i++) {
            Elf64_Phdr phdr;
            off_t offset = (off_t)(header.e_phoff + i * sizeof(phdr));
            if (pread(fd, &phdr, sizeof(phdr), offset) != sizeof(phdr)) {
                close(fd);
                goto malformed_trusted;
            }
            if (phdr.p_type == PT_LOAD && phdr.p_memsz &&
                phdr.p_vaddr < result) {
                result = phdr.p_vaddr;
            }
        }
        close(fd);
        if (result == UINT64_MAX) goto malformed_trusted;
        *base = result;
        return 0;
    }

    gchar *contents = NULL;
    gsize size = 0;
    GError *gerror = NULL;
    if (!g_file_get_contents(path, &contents, &size, &gerror)) {
        if (error && error_size) {
            snprintf(error, error_size, "%s: %s", path,
                     gerror ? gerror->message : "cannot read source");
        }
        g_clear_error(&gerror);
        return -1;
    }
    LatFileDigest *checksum = lat_file_digest_new();
    lat_file_digest_update(checksum, (const guchar *)contents, size);
    gsize digest_size = 32;
    lat_file_digest_get(checksum, digest, &digest_size);
    lat_file_digest_free(checksum);
    if (digest_size != 32) goto malformed;
    Elf64_Ehdr header;
    if (size < sizeof(header)) goto malformed;
    memcpy(&header, contents, sizeof(header));
    if (memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
        header.e_phoff > size ||
        header.e_phnum > (size - header.e_phoff) / sizeof(Elf64_Phdr)) {
        goto malformed;
    }
    uint64_t result = UINT64_MAX;
    for (uint16_t i = 0; i < header.e_phnum; i++) {
        Elf64_Phdr phdr;
        memcpy(&phdr, contents + header.e_phoff + i * sizeof(phdr),
               sizeof(phdr));
        if (phdr.p_type == PT_LOAD && phdr.p_memsz && phdr.p_vaddr < result) {
            result = phdr.p_vaddr;
        }
    }
    if (result == UINT64_MAX) goto malformed;
    g_free(contents);
    *base = result;
    return 0;

malformed:
    g_free(contents);
malformed_trusted:
    if (error && error_size) {
        snprintf(error, error_size,
                 "%s: cannot determine preferred guest base", path);
    }
    return -1;
}

static int add_parallel_dynamic_entries(const char *path, CfgProgram *program,
                                        char *error, size_t error_size)
{
    gchar *contents = NULL;
    gsize size = 0;
    if (!g_file_get_contents(path, &contents, &size, NULL) ||
        size < sizeof(Elf64_Ehdr)) {
        g_free(contents);
        return fail(error, error_size, "cannot read ELF dynamic symbols");
    }
    const unsigned char *file = (const void *)contents;
    const Elf64_Ehdr *header = (const void *)file;
    if (header->e_shentsize != sizeof(Elf64_Shdr) ||
        header->e_shoff > size ||
        header->e_shnum > (size - header->e_shoff) / sizeof(Elf64_Shdr)) {
        g_free(contents);
        return fail(error, error_size, "invalid ELF section table");
    }
    const Elf64_Shdr *sections = (const void *)(file + header->e_shoff);
    const char *section_names = NULL;
    size_t section_names_size = 0;
    if (header->e_shstrndx < header->e_shnum) {
        const Elf64_Shdr *names = &sections[header->e_shstrndx];
        if (names->sh_offset <= size && names->sh_size <= size - names->sh_offset) {
            section_names = (const void *)(file + names->sh_offset);
            section_names_size = names->sh_size;
        }
    }
    GHashTable *parallel_pcs = g_hash_table_new_full(
        g_int64_hash, g_int64_equal, g_free, NULL);
    for (size_t i = 0; i < program->tb_count; i++) {
        if (program->tbs[i].semantic_flags !=
            (CFG_TB_CODE64 | CFG_TB_PARALLEL)) {
            continue;
        }
        uint64_t *key = g_new(uint64_t, 1);
        *key = program->tbs[i].start;
        g_hash_table_add(parallel_pcs, key);
    }
    for (uint16_t section = 0; section < header->e_shnum; section++) {
        const Elf64_Shdr *symbols = &sections[section];
        if (symbols->sh_type != SHT_DYNSYM ||
            symbols->sh_entsize != sizeof(Elf64_Sym) ||
            symbols->sh_offset > size ||
            symbols->sh_size > size - symbols->sh_offset) {
            continue;
        }
        size_t count = symbols->sh_size / sizeof(Elf64_Sym);
        const Elf64_Sym *entries = (const void *)(file + symbols->sh_offset);
        if (count > (SIZE_MAX / sizeof(*program->tbs)) - program->tb_count) {
            g_hash_table_destroy(parallel_pcs);
            g_free(contents);
            return fail(error, error_size,
                        "too many dynamic function entries");
        }
        CfgTb *next = realloc(program->tbs,
                              (program->tb_count + count) * sizeof(*next));
        if (!next && count) {
            g_hash_table_destroy(parallel_pcs);
            g_free(contents);
            return fail(error, error_size,
                        "out of memory adding dynamic function entry");
        }
        program->tbs = next;
        for (size_t i = 0; i < count; i++) {
            unsigned int type = ELF64_ST_TYPE(entries[i].st_info);
            uint64_t pc = entries[i].st_value;
            if ((type != STT_FUNC && type != STT_GNU_IFUNC) || !pc ||
                !cfg_program_address_is_executable(program, pc)) {
                continue;
            }
            if (g_hash_table_contains(parallel_pcs, &pc)) {
                continue;
            }
            program->tbs[program->tb_count++] = (CfgTb) {
                .start = pc,
                .end = pc + 1,
                .terminator_pc = pc,
                .selected = true,
                .semantic_flags = CFG_TB_CODE64 | CFG_TB_PARALLEL |
                                  CFG_TB_BOUNDED,
                .terminator = CFG_TB_FALLTHROUGH,
            };
            uint64_t *key = g_new(uint64_t, 1);
            *key = pc;
            g_hash_table_add(parallel_pcs, key);
        }
    }

    /* A classic x86-64 PLT entry has a second entry point at byte 6.  The
     * dynamic linker returns there on the first call, so it is a real runtime
     * TB even though no direct branch in the ELF points to it.  Strict AOT can
     * be the first user of a symbol itself; do not require a profiling run to
     * have happened to exercise every lazy binding. */
    if (header->e_machine == EM_X86_64 && section_names) {
        size_t candidate_count = 0;
        for (uint16_t section = 0; section < header->e_shnum; section++) {
            const Elf64_Shdr *plt = &sections[section];
            if (plt->sh_name >= section_names_size ||
                strcmp(section_names + plt->sh_name, ".plt") ||
                plt->sh_offset > size || plt->sh_size > size - plt->sh_offset) {
                continue;
            }
            size_t entry_size = plt->sh_entsize ? plt->sh_entsize : 16;
            if (entry_size >= 16) candidate_count += plt->sh_size / entry_size;
        }
        if (candidate_count > (SIZE_MAX / sizeof(*program->tbs)) -
                              program->tb_count) {
            g_hash_table_destroy(parallel_pcs);
            g_free(contents);
            return fail(error, error_size, "too many PLT runtime entries");
        }
        CfgTb *next = realloc(
            program->tbs,
            (program->tb_count + candidate_count) * sizeof(*next));
        if (!next && candidate_count) {
            g_hash_table_destroy(parallel_pcs);
            g_free(contents);
            return fail(error, error_size,
                        "out of memory adding PLT runtime entries");
        }
        program->tbs = next;
        for (uint16_t section = 0; section < header->e_shnum; section++) {
            const Elf64_Shdr *plt = &sections[section];
            if (plt->sh_name >= section_names_size ||
                strcmp(section_names + plt->sh_name, ".plt") ||
                plt->sh_offset > size || plt->sh_size > size - plt->sh_offset) {
                continue;
            }
            size_t entry_size = plt->sh_entsize ? plt->sh_entsize : 16;
            if (entry_size < 16) continue;
            const uint8_t *bytes = file + plt->sh_offset;
            for (size_t offset = 0; offset + 16 <= plt->sh_size;
                 offset += entry_size) {
                /* push imm32; jmp rel32 is the lazy-binding continuation. */
                if (bytes[offset + 6] != 0x68 || bytes[offset + 11] != 0xe9) {
                    continue;
                }
                uint64_t pc = plt->sh_addr + offset + 6;
                if (g_hash_table_contains(parallel_pcs, &pc)) continue;
                program->tbs[program->tb_count++] = (CfgTb) {
                    .start = pc,
                    .end = pc + 1,
                    .terminator_pc = pc,
                    .selected = true,
                    .semantic_flags = CFG_TB_CODE64 | CFG_TB_PARALLEL |
                                      CFG_TB_BOUNDED,
                    .terminator = CFG_TB_FALLTHROUGH,
                };
                uint64_t *key = g_new(uint64_t, 1);
                *key = pc;
                g_hash_table_add(parallel_pcs, key);
            }
        }
    }
    g_hash_table_destroy(parallel_pcs);
    g_free(contents);
    return 0;
}

typedef struct PcSet {
    uint64_t *keys;
    unsigned char *used;
    size_t mask;
} PcSet;

static size_t pc_set_slot(uint64_t pc, size_t mask)
{
    pc ^= pc >> 30;
    pc *= UINT64_C(0xbf58476d1ce4e5b9);
    pc ^= pc >> 27;
    pc *= UINT64_C(0x94d049bb133111eb);
    pc ^= pc >> 31;
    return pc & mask;
}

static int pc_set_init(PcSet *set, size_t expected)
{
    size_t capacity = 1;
    while (capacity < expected * 2) {
        capacity <<= 1;
    }
    set->keys = malloc(capacity * sizeof(*set->keys));
    set->used = calloc(capacity, 1);
    set->mask = capacity - 1;
    return set->keys && set->used ? 0 : -1;
}

static void pc_set_destroy(PcSet *set)
{
    free(set->used);
    free(set->keys);
}

static int pc_set_contains(const PcSet *set, uint64_t pc)
{
    size_t slot = pc_set_slot(pc, set->mask);
    while (set->used[slot]) {
        if (set->keys[slot] == pc) {
            return 1;
        }
        slot = (slot + 1) & set->mask;
    }
    return 0;
}

static void pc_set_add(PcSet *set, uint64_t pc)
{
    size_t slot = pc_set_slot(pc, set->mask);
    while (set->used[slot] && set->keys[slot] != pc) {
        slot = (slot + 1) & set->mask;
    }
    set->keys[slot] = pc;
    set->used[slot] = 1;
}

static size_t first_containing_function(const CfgProgram *program,
                                        const uint64_t *prefix_end,
                                        uint64_t address)
{
    size_t low = 0;
    size_t high = program->function_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (program->functions[middle].start <= address) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    size_t limit = low;
    low = 0;
    high = limit;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (prefix_end[middle] <= address) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < limit ? low : SIZE_MAX;
}

static int expand_bounded_parallel_functions(CfgProgram *program,
                                             size_t template_count,
                                             char *error, size_t error_size)
{
    if (template_count > (SIZE_MAX / sizeof(*program->tbs)) -
                         program->tb_count ||
        program->tb_count > SIZE_MAX - template_count) {
        return fail(error, error_size,
                    "too many bounded parallel CFG blocks");
    }
    PcSet parallel_pcs = {0};
    if (pc_set_init(&parallel_pcs, program->tb_count + template_count)) {
        pc_set_destroy(&parallel_pcs);
        return fail(error, error_size,
                    "out of memory indexing parallel CFG blocks");
    }
    uint64_t *function_prefix_end = malloc(
        program->function_count * sizeof(*function_prefix_end));
    if (!function_prefix_end && program->function_count) {
        pc_set_destroy(&parallel_pcs);
        return fail(error, error_size,
                    "out of memory indexing CFG functions");
    }
    uint64_t maximum_end = 0;
    for (size_t i = 0; i < program->function_count; i++) {
        const CfgProgramFunction *fn = &program->functions[i];
        uint64_t end = !fn->tb_count ? 0 :
            (fn->size > UINT64_MAX - fn->start ?
             UINT64_MAX : fn->start + fn->size);
        if (end > maximum_end) {
            maximum_end = end;
        }
        function_prefix_end[i] = maximum_end;
    }
    for (size_t i = 0; i < program->tb_count; i++) {
        if (!program->tbs[i].selected ||
            !(program->tbs[i].semantic_flags & CFG_TB_PARALLEL)) continue;
        pc_set_add(&parallel_pcs, program->tbs[i].start);
    }
    CfgTb *expanded = realloc(
        program->tbs,
        (program->tb_count + template_count) * sizeof(*expanded));
    if (!expanded && template_count) {
        free(function_prefix_end);
        pc_set_destroy(&parallel_pcs);
        return fail(error, error_size,
                    "out of memory adding bounded parallel CFG blocks");
    }
    program->tbs = expanded;
    size_t bounded_entry_count = program->tb_count;
    for (size_t i = 0; i < bounded_entry_count; i++) {
        CfgTb *entry = &program->tbs[i];
        if (!entry->selected ||
            !(entry->semantic_flags & CFG_TB_PARALLEL)) continue;
        size_t f = first_containing_function(
            program, function_prefix_end, entry->start);
        if (f != SIZE_MAX) {
            const CfgProgramFunction *fn = &program->functions[f];
            /* Preserve the real CFG block at the function entry instead of
             * a one-byte observed or synthetic placeholder. */
            CfgTb real_entry = program->tbs[fn->first_tb];
            real_entry.selected = true;
            real_entry.observed = entry->observed;
            real_entry.semantic_flags = CFG_TB_CODE64 | CFG_TB_PARALLEL |
                                        CFG_TB_BOUNDED;
            real_entry.first_edge = 0;
            real_entry.edge_count = 0;
            if (entry->start == fn->start) {
                *entry = real_entry;
            } else if (!pc_set_contains(&parallel_pcs, real_entry.start)) {
                real_entry.observed = false;
                program->tbs[program->tb_count++] = real_entry;
                pc_set_add(&parallel_pcs, real_entry.start);
            }
            for (size_t j = 0; j < fn->tb_count; j++) {
                const CfgTb *source = &program->tbs[fn->first_tb + j];
                if (pc_set_contains(&parallel_pcs, source->start)) {
                    continue;
                }
                CfgTb added = *source;
                added.selected = true;
                added.observed = false;
                added.semantic_flags = CFG_TB_CODE64 | CFG_TB_PARALLEL |
                                       CFG_TB_BOUNDED;
                added.first_edge = 0;
                added.edge_count = 0;
                program->tbs[program->tb_count++] = added;
                pc_set_add(&parallel_pcs, source->start);
            }
        }
    }
    free(function_prefix_end);
    pc_set_destroy(&parallel_pcs);
    return 0;
}

static int select_all_parallel_cfg(CfgProgram *program, size_t template_count,
                                   char *error, size_t error_size)
{
    if (template_count > (SIZE_MAX / sizeof(*program->tbs)) -
                         program->tb_count) {
        return fail(error, error_size, "too many parallel CFG blocks");
    }
    PcSet parallel_pcs = {0};
    if (pc_set_init(&parallel_pcs, program->tb_count + template_count)) {
        return fail(error, error_size,
                    "out of memory indexing parallel CFG blocks");
    }
    for (size_t i = 0; i < program->tb_count; i++) {
        if (program->tbs[i].selected &&
            (program->tbs[i].semantic_flags & CFG_TB_PARALLEL)) {
            pc_set_add(&parallel_pcs, program->tbs[i].start);
        }
    }
    CfgTb *expanded = realloc(
        program->tbs,
        (program->tb_count + template_count) * sizeof(*expanded));
    if (!expanded && template_count) {
        pc_set_destroy(&parallel_pcs);
        return fail(error, error_size,
                    "out of memory adding parallel CFG blocks");
    }
    program->tbs = expanded;
    for (size_t i = 0; i < template_count; i++) {
        if (pc_set_contains(&parallel_pcs, program->tbs[i].start)) {
            continue;
        }
        CfgTb added = program->tbs[i];
        added.selected = true;
        added.observed = false;
        added.semantic_flags = CFG_TB_CODE64 | CFG_TB_PARALLEL |
                               CFG_TB_BOUNDED;
        added.first_edge = 0;
        added.edge_count = 0;
        program->tbs[program->tb_count++] = added;
        pc_set_add(&parallel_pcs, added.start);
    }
    pc_set_destroy(&parallel_pcs);
    return 0;
}

enum {
    CLOSURE_SCAN_MAX_WORKERS = 8,
    CLOSURE_SCAN_GRAIN = 128,
    CLOSURE_SCAN_BATCH = 8192,
};

typedef struct {
    union {
        uint64_t direct[2];
        uint64_t *extended;
    } targets;
    unsigned count;
} ClosureScanResult;

struct LatcTbClosure {
    ElfFile elf;
    const CfgProgram *program;
    IjmpSection *sections;
    size_t section_count;
    uint8_t *seen_bits;
    uint64_t seen_start;
    uint64_t seen_size;
    GHashTable *seen_sparse;
    GHashTable *noreturn_calls;
    GArray *pending;
    guint next_node;
    unsigned workers;
    ClosureScanResult *scanned;
    guint scan_next, scan_count;
    uint64_t targets[IJMP_MAX_TARGETS + 2];
    unsigned target_count;
    unsigned next_target;
    bool failed;
};

static void closure_init_seen(LatcTbClosure *closure)
{
    const CfgProgram *program = closure->program;
    const CfgExecRange *dense = NULL;
    const uint64_t max_bitmap_bytes = UINT64_C(64) << 20;
    /* Index one executable range, not the virtual gaps between ranges. */
    for (size_t i = 0; i < program->exec_range_count; i++) {
        const CfgExecRange *range = &program->exec_ranges[i];
        if (range->size && range->size <= 8 * max_bitmap_bytes &&
            (!dense || range->size > dense->size)) {
            dense = range;
        }
    }
    if (dense) {
        closure->seen_bits = g_try_malloc0((dense->size + 7) / 8);
        if (closure->seen_bits) {
            closure->seen_start = dense->start;
            closure->seen_size = dense->size;
        }
    }
    closure->seen_sparse = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                                g_free, NULL);
}

static bool closure_mark_seen(LatcTbClosure *closure, uint64_t pc)
{
    if (pc >= closure->seen_start &&
        pc - closure->seen_start < closure->seen_size) {
        uint64_t offset = pc - closure->seen_start;
        uint8_t *byte = &closure->seen_bits[offset / 8];
        uint8_t mask = 1u << (offset % 8);
        if (*byte & mask) return false;
        *byte |= mask;
        return true;
    }
    if (g_hash_table_contains(closure->seen_sparse, &pc)) return false;
    uint64_t *key = g_new(uint64_t, 1);
    *key = pc;
    g_hash_table_add(closure->seen_sparse, key);
    return true;
}

void latc_tb_closure_free(LatcTbClosure *closure)
{
    if (closure) {
        for (guint i = closure->scan_next; i < closure->scan_count; i++) {
            if (closure->scanned[i].count > 2) {
                g_free(closure->scanned[i].targets.extended);
            }
        }
        g_free(closure->scanned);
        g_array_free(closure->pending, TRUE);
        g_free(closure->seen_bits);
        g_hash_table_destroy(closure->seen_sparse);
        g_clear_pointer(&closure->noreturn_calls, g_hash_table_destroy);
        free(closure->sections);
        elf_free(&closure->elf);
        g_free(closure);
    }
}

LatcTbClosure *latc_tb_closure_new(const char *path, const CfgProgram *program,
                                  unsigned workers,
                                  char *error, size_t error_size)
{
    if (!path || !program) {
        fail(error, error_size, "missing direct TB closure input");
        return NULL;
    }
    LatcTbClosure *closure = g_new0(LatcTbClosure, 1);
    elf_load(path, &closure->elf);
    closure->program = program;
    closure->workers = MIN(workers, CLOSURE_SCAN_MAX_WORKERS);
    closure->sections = elf_build_ijmp_sections(&closure->elf,
                                               &closure->section_count);
    closure_init_seen(closure);
    closure->pending = g_array_new(FALSE, FALSE, sizeof(uint64_t));
    for (size_t i = 0; i < program->tb_count; i++) {
        const CfgTb *tb = &program->tbs[i];
        if (tb->noreturn_call) {
            if (!closure->noreturn_calls) {
                closure->noreturn_calls = g_hash_table_new_full(
                    g_int64_hash, g_int64_equal, g_free, NULL);
            }
            uint64_t *call = g_new(uint64_t, 1);
            *call = tb->terminator_pc;
            g_hash_table_add(closure->noreturn_calls, call);
        }
        if (tb->selected && (tb->semantic_flags & CFG_TB_PARALLEL) &&
            closure_mark_seen(closure, tb->start)) {
            if (closure->pending->len == G_MAXUINT) {
                fail(error, error_size, "direct TB closure queue too large");
                latc_tb_closure_free(closure);
                return NULL;
            }
            g_array_append_val(closure->pending, tb->start);
        }
    }
    return closure;
}

static unsigned closure_scan_node(const LatcTbClosure *closure, uint64_t pc,
                                   uint64_t *targets)
{
    const ElfFile *elf = &closure->elf;
    unsigned section;
    uint64_t offset;
    if (!elf_find_exec_section_for_range(elf, pc, 1, &section) ||
        !elf_function_file_offset(elf, pc, 1, section, &offset)) {
        return 0;
    }
    const Elf64_Shdr *sh = &elf->sh[section];
    size_t available = sh->sh_size - (pc - sh->sh_addr);
    if (offset > elf->size || available > elf->size - offset) {
        return 0;
    }
    size_t cursor = 0;
    size_t starts[254];
    unsigned instructions = 0;
    Insn insn = {0};
    while (instructions < G_N_ELEMENTS(starts) && cursor < available) {
        insn = cfg_decode_insn(elf->data + offset, available, pc, cursor);
        if (!insn.len || insn.len > available - cursor) {
            break;
        }
        starts[instructions++] = cursor;
        cursor += insn.len;
        if (insn.kind != INSN_NORMAL) {
            break;
        }
    }
    if (!cursor) {
        return 0;
    }
    unsigned count = 0;
    if (insn.has_target) {
        targets[count++] = insn.target;
    }
    bool returning_call = insn.kind == INSN_CALL && (!closure->noreturn_calls ||
        !g_hash_table_contains(closure->noreturn_calls, &insn.addr));
    if (insn.kind == INSN_NORMAL || returning_call ||
        insn.kind == INSN_ICALL || insn.kind == INSN_JCC ||
        insn.kind == INSN_SYSCALL) {
        targets[count++] = pc + cursor;
    }
    if (insn.kind == INSN_JCC) {
        IjmpContext context = {
            .file = elf->data, .file_size = elf->size,
            .sections = closure->sections,
            .section_count = closure->section_count,
            .inbound = closure->program->inbound,
            .inbound_count = closure->program->inbound_count,
            .inbound_complete = true,
            .func_addr = pc,
        };
        IjmpResult resolved;
        /* Candidates are increasing instruction starts in this ELF section. */
        IjmpEntryScan scan = {0};
        for (unsigned i = 0; i < instructions; i++) {
            size_t at = starts[i];
            context.func_addr = pc + at;
            if (ijmp_resolve_next_bounded_pic_entry(&context,
                    elf->data + offset + at, available - at, &scan, &resolved)) {
                for (size_t k = 0; k < resolved.count; k++) {
                    targets[count++] = resolved.targets[k];
                }
                break;
            }
        }
    }
    return count;
}

typedef struct {
    const LatcTbClosure *closure;
    const uint64_t *pcs;
    ClosureScanResult *results;
    guint count;
} ClosureScanTask;

static gpointer closure_scan_task(gpointer opaque)
{
    ClosureScanTask *task = opaque;
    uint64_t targets[IJMP_MAX_TARGETS + 2];
    for (guint i = 0; i < task->count; i++) {
        ClosureScanResult *result = &task->results[i];
        unsigned count = closure_scan_node(task->closure, task->pcs[i], targets);
        result->count = count;
        uint64_t *out = result->targets.direct;
        if (count > 2) {
            out = g_new(uint64_t, count);
            result->targets.extended = out;
        }
        memcpy(out, targets, count * sizeof(*out));
    }
    return NULL;
}

static void closure_scan_pending(LatcTbClosure *closure, size_t work_budget)
{
    guint count = MIN(MIN(work_budget, CLOSURE_SCAN_BATCH),
                      closure->pending->len - closure->next_node);
    unsigned workers = MIN(closure->workers, count / CLOSURE_SCAN_GRAIN);
    if (workers < 2) return;
    if (!closure->scanned) {
        closure->scanned = g_try_new(ClosureScanResult, CLOSURE_SCAN_BATCH);
        if (!closure->scanned) {
            closure->workers = 1;
            return;
        }
    }
    /* Until every scan joins, the queued PCs and proof inputs are read-only.
     * Only the consumer below changes the frontier or spends work credits. */
    const uint64_t *pcs = &g_array_index(closure->pending, uint64_t,
                                        closure->next_node);
    ClosureScanTask tasks[CLOSURE_SCAN_MAX_WORKERS];
    GThread *threads[CLOSURE_SCAN_MAX_WORKERS] = {0};
    for (unsigned i = 0; i < workers; i++) {
        guint first = i * count / workers;
        guint end = (i + 1) * count / workers;
        tasks[i] = (ClosureScanTask){closure, pcs + first,
                                     closure->scanned + first, end - first};
        if (i) {
            threads[i] = g_thread_try_new("latc-closure", closure_scan_task,
                                            &tasks[i], NULL);
        }
    }
    for (unsigned i = 0; i < workers; i++) {
        if (threads[i]) g_thread_join(threads[i]);
        else closure_scan_task(&tasks[i]);
    }
    closure->scan_next = 0;
    closure->scan_count = count;
}

/* Hand off the complete successor list before consuming any target budget. */
static void closure_load_node(LatcTbClosure *closure, size_t work_budget)
{
    if (closure->workers > 1 && closure->scan_next == closure->scan_count) {
        closure_scan_pending(closure, work_budget);
    }
    uint64_t pc = g_array_index(closure->pending, uint64_t, closure->next_node++);
    closure->next_target = 0;
    if (closure->scan_next == closure->scan_count) {
        closure->target_count = closure_scan_node(closure, pc, closure->targets);
        return;
    }
    const ClosureScanResult *result = &closure->scanned[closure->scan_next++];
    closure->target_count = result->count;
    const uint64_t *targets = result->count > 2 ? result->targets.extended :
                                                result->targets.direct;
    memcpy(closure->targets, targets, result->count * sizeof(*targets));
    if (result->count > 2) g_free(result->targets.extended);
}

int latc_tb_closure_advance(LatcTbClosure *closure, size_t work_budget,
                             size_t target_budget, CfgTb **targets,
                             size_t *target_count, bool *done,
                             char *error, size_t error_size)
{
    if (!targets || !target_count || !done) {
        return fail(error, error_size, "missing direct TB closure output");
    }
    *targets = NULL;
    *target_count = 0;
    *done = false;
    if (!closure || closure->failed || !work_budget || !target_budget ||
        target_budget > G_MAXUINT) {
        return fail(error, error_size, "invalid direct TB closure budget/state");
    }
    GArray *added = g_array_new(FALSE, FALSE, sizeof(CfgTb));
    while (work_budget && added->len < target_budget) {
        if (closure->next_target == closure->target_count) {
            if (closure->next_node == closure->pending->len) {
                break;
            }
            closure_load_node(closure, work_budget);
            work_budget--;
            continue;
        }
        uint64_t target = closure->targets[closure->next_target++];
        work_budget--;
        if (!cfg_program_address_is_executable(closure->program, target) ||
            !closure_mark_seen(closure, target)) {
            continue;
        }
        if (closure->pending->len == G_MAXUINT) {
            closure->failed = true;
            g_array_free(added, TRUE);
            return fail(error, error_size, "direct TB closure queue too large");
        }
        g_array_append_val(closure->pending, target);
        CfgTb tb = {
            .start = target,
            .end = target + 1,
            .terminator_pc = target,
            .selected = true,
            .semantic_flags = CFG_TB_CODE64 | CFG_TB_PARALLEL |
                              CFG_TB_BOUNDED,
            .terminator = CFG_TB_FALLTHROUGH,
        };
        g_array_append_val(added, tb);
    }
    *done = closure->next_node == closure->pending->len &&
            closure->next_target == closure->target_count;
    *target_count = added->len;
    *targets = (CfgTb *)g_array_free(added, FALSE);
    return 0;
}

/* Legacy one-shot selection; callers of the session API can resume instead. */
static int close_parallel_targets(const char *path, CfgProgram *program,
                                 char *error, size_t error_size)
{
    uint64_t budget = UINT64_MAX;
    const char *limit = getenv("LATC_TBSET_CLOSURE_LIMIT");
    if (limit && *limit) {
        budget = strtoull(limit, NULL, 0);
    }
    if (!budget) {
        return 0;
    }
    LatcTbClosure *closure = latc_tb_closure_new(path, program, 1,
                                               error, error_size);
    if (!closure) return -1;
    CfgTb *added = NULL;
    size_t count = 0;
    bool done = false;
    int result = latc_tb_closure_advance(closure, SIZE_MAX,
        MIN(budget, LAT_AOT_V2_TBSET_RECORD_LIMIT + 1),
        &added, &count, &done, error, error_size);
    if (!result && closure->pending->len > LAT_AOT_V2_TBSET_RECORD_LIMIT) {
        result = fail(error, error_size, "direct TB closure too large");
    }
    if (!result && !done) {
        fprintf(stderr,
                "latc: TB closure truncated at %zu added targets\n", count);
    }
    if (!result && count > SIZE_MAX / sizeof(*program->tbs) -
                            program->tb_count) {
        result = fail(error, error_size, "too many direct TB closure entries");
    }
    if (!result && count) {
        CfgTb *next = realloc(program->tbs,
                              (program->tb_count + count) * sizeof(*next));
        if (!next) {
            result = fail(error, error_size,
                          "out of memory closing TB targets");
        } else {
            program->tbs = next;
            memcpy(next + program->tb_count, added, count * sizeof(*next));
            program->tb_count += count;
        }
    }
    g_free(added);
    latc_tb_closure_free(closure);
    return result;
}

static int tbset_apply(const char *path, const char *source_path,
                     CfgProgram *program,
                     bool ignore_outside_exec, size_t *matched,
                     size_t *unmatched, size_t *ignored, uint8_t digest[32],
                     const uint8_t expected_sha256[32],
                     bool discovery, bool input_static,
                     char *error, size_t error_size)
{
    uint64_t load_base;
    LatPeImageV2 pe;
    LatTbKeySet set;
    if (source_identity(source_path, digest, &load_base, &pe,
                        error, error_size)) {
        return -1;
    }
    bool pe32 = pe.section_count && pe.machine == LAT_PE_MACHINE_I386;
    uint32_t key_flags = LAT_AOT_TB_PARALLEL |
                        (pe32 ? 0 : LAT_AOT_TB_CODE64);
    if (lat_tb_key_set_read_file_mode(path, digest, expected_sha256, key_flags,
                                     &set, error, error_size)) {
        return -1;
    }
    size_t hit = 0, miss = 0, skip = 0;
    const char *trace_pc_text = getenv("LATC_TRACE_TBSET_PC");
    uint64_t trace_pc = trace_pc_text && *trace_pc_text ?
                        strtoull(trace_pc_text, NULL, 0) : UINT64_MAX;
    bool has_parallel = false;
    const char *selection = getenv("LATC_TBSET_SELECTION");
    bool exact_selection = selection &&
        (!strcmp(selection, "exact") || !strcmp(selection, "exact-static"));
    bool static_input = input_static ||
        (selection && !strcmp(selection, "exact-static"));
    const char *effective = pe.section_count && static_input ?
                            getenv("LATC_SINGLE_GEN_CONFIG_VERIFY") : NULL;
    if (pe.section_count && (!exact_selection || discovery ||
                             (static_input && (!effective || !*effective)))) {
        lat_tb_key_set_destroy(&set);
        return fail(error, error_size,
                    "PE compilation requires an explicit exact TB set");
    }
    if (selection && *selection && strcmp(selection, "bounded") &&
        strcmp(selection, "cfg") && !exact_selection) {
        lat_tb_key_set_destroy(&set);
        return fail(error, error_size, "invalid LATC_TBSET_SELECTION");
    }
    bool bounded_selection = exact_selection ||
        (selection && !strcmp(selection, "bounded"));
    bool expand_functions = !exact_selection && (!bounded_selection ||
        getenv("LATC_TBSET_EXPAND_FUNCTIONS") != NULL);
    size_t template_count = program->tb_count;
    if (set.count > (SIZE_MAX / sizeof(*program->tbs)) -
                    program->tb_count) {
        lat_tb_key_set_destroy(&set);
        return fail(error, error_size, "too many TB key entries");
    }
    CfgTb *reserved = realloc(
        program->tbs,
        (program->tb_count + set.count) * sizeof(*reserved));
    if (!reserved && set.count) {
        lat_tb_key_set_destroy(&set);
        return fail(error, error_size, "out of memory adding TB key entries");
    }
    program->tbs = reserved;
    TbTemplateIndex *templates = malloc(template_count * sizeof(*templates));
    if (!templates && template_count) {
        lat_tb_key_set_destroy(&set);
        return fail(error, error_size, "out of memory indexing CFG blocks");
    }
    bool templates_sorted = true;
    for (size_t i = 0; i < template_count; i++) {
        templates[i] = (TbTemplateIndex) {
            .pc = program->tbs[i].start,
            .flags = program->tbs[i].semantic_flags,
            .index = i,
        };
        if (i && templates[i - 1].pc > templates[i].pc) {
            templates_sorted = false;
        }
    }
    if (!templates_sorted) {
        sort_template_indices(templates, template_count);
    }
    for (size_t record = 0; record < set.count; record++) {
        const LatTbKey *key = &set.keys[record];
        has_parallel |= !!(key->flags & CFG_TB_PARALLEL);
        if (key->guest_rva > UINT64_MAX - load_base) {
            free(templates);
            lat_tb_key_set_destroy(&set);
            return fail(error, error_size, "TB key address overflows");
        }
        uint64_t pc = key->guest_rva + load_base;
        bool executable = pe.section_count ?
            lat_pe_image_exec_offset_v2(&pe, key->guest_rva, NULL, NULL) :
            cfg_program_address_is_executable(program, pc);
        size_t template_index;
        size_t exact_index;
        template_lookup(templates, template_count, pc, key->flags,
                        &template_index, &exact_index);
        bool found = exact_index != SIZE_MAX && (!pe.section_count || executable);
        /* The on-disk key set is already unique.  Only pre-existing CFG
         * templates can match; entries appended by this loop cannot. */
        if (found) {
            program->tbs[exact_index].selected = true;
            program->tbs[exact_index].observed = !static_input;
        }
        if (pc == trace_pc) {
            fprintf(stderr,
                    "latc: tbset trace pc=0x%llx record=%zu found=%d "
                    "exact=%zu template=%zu executable=%d\n",
                    (unsigned long long)pc, record, found, exact_index,
                    template_index,
                    executable);
        }
        if (found) {
            hit++;
        } else if (executable) {
                CfgTb added = template_index != SIZE_MAX ?
                    program->tbs[template_index] : (CfgTb) {
                    .start = pc,
                    .end = pc + 1,
                    .terminator_pc = pc,
                    .terminator = CFG_TB_FALLTHROUGH,
                };
            added.selected = true;
            added.observed = !static_input;
            added.semantic_flags = key->flags;
            added.first_edge = 0;
            added.edge_count = 0;
            program->tbs[program->tb_count++] = added;
            miss++;
        } else if (ignore_outside_exec) {
            skip++;
        } else {
            if (error && error_size) {
                snprintf(error, error_size,
                         "%s: key %zu address 0x%" PRIx64
                         " is outside executable source sections",
                         path, record, pc);
            }
            free(templates);
            lat_tb_key_set_destroy(&set);
            return -1;
        }
    }
    if (has_parallel && !exact_selection && add_parallel_dynamic_entries(
            source_path, program, error, error_size)) {
        free(templates);
        lat_tb_key_set_destroy(&set);
        return -1;
    }
    bool full_parallel_cfg = template_count <= 49152 ||
        (template_count <= 81920 &&
         program->resolved_jump_table_targets >= 1024);
    if (has_parallel && !bounded_selection && full_parallel_cfg &&
        select_all_parallel_cfg(
            program, template_count, error, error_size)) {
        free(templates);
        lat_tb_key_set_destroy(&set);
        return -1;
    }
    if (!bounded_selection) {
        GQueue reachable = G_QUEUE_INIT;
        for (size_t i = 0; i < template_count; i++) {
            if (program->tbs[i].selected) {
                g_queue_push_tail(&reachable, GSIZE_TO_POINTER(i + 1));
            }
        }
        while (!g_queue_is_empty(&reachable)) {
            size_t index = GPOINTER_TO_SIZE(g_queue_pop_head(&reachable)) - 1;
            const CfgTb *tb = &program->tbs[index];
            for (size_t edge_index = tb->first_edge;
                 edge_index < tb->first_edge + tb->edge_count; edge_index++) {
                const CfgProgramEdge *edge = &program->edges[edge_index];
                if (edge->resolution != CFG_EDGE_STATIC) {
                    continue;
                }
                size_t target_index;
                size_t exact_index;
                template_lookup(templates, template_count, edge->to,
                                program->tbs[index].semantic_flags,
                                &target_index, &exact_index);
                if (target_index == SIZE_MAX ||
                    program->tbs[target_index].selected) {
                    continue;
                }
                program->tbs[target_index].selected = true;
                program->tbs[target_index].semantic_flags |= CFG_TB_BOUNDED;
                g_queue_push_tail(&reachable,
                                  GSIZE_TO_POINTER(target_index + 1));
            }
        }
    }
    if (has_parallel && expand_functions &&
        expand_bounded_parallel_functions(
            program, template_count, error, error_size)) {
        free(templates);
        lat_tb_key_set_destroy(&set);
        return -1;
    }
    if (has_parallel && !exact_selection && !discovery &&
        close_parallel_targets(source_path, program,
                                                error, error_size)) {
        free(templates);
        lat_tb_key_set_destroy(&set);
        return -1;
    }
    if (!pe.section_count) exclude_unsupported_static(source_path, program);
    for (size_t i = 0; i < program->tb_count; i++) {
        if (program->tbs[i].selected) {
            program->tbs[i].semantic_flags |= CFG_TB_BOUNDED;
        }
        if (trace_pc != UINT64_MAX && program->tbs[i].start == trace_pc) {
            fprintf(stderr,
                    "latc: tbset trace result index=%zu selected=%d "
                    "observed=%d flags=0x%x end=0x%llx\n", i,
                    program->tbs[i].selected, program->tbs[i].observed,
                    program->tbs[i].semantic_flags,
                    (unsigned long long)program->tbs[i].end);
        }
    }
    free(templates);
    lat_tb_key_set_destroy(&set);
    if (matched) *matched = hit;
    if (unmatched) *unmatched = miss;
    if (ignored) *ignored = skip;
    return 0;
}

int latc_tbset_apply(const char *path, const char *source_path,
                     CfgProgram *program,
                     bool ignore_outside_exec, size_t *matched,
                     size_t *unmatched, size_t *ignored, uint8_t digest[32],
                     char *error, size_t error_size)
{
    return tbset_apply(path, source_path, program, ignore_outside_exec,
                        matched, unmatched, ignored, digest, NULL, false, false,
                        error, error_size);
}

int latc_tbset_apply_verified(const char *path, const char *source_path,
                              CfgProgram *program, uint8_t digest[32],
                              const uint8_t expected_sha256[32],
                              char *error, size_t error_size)
{
    return tbset_apply(path, source_path, program, true, NULL, NULL, NULL,
                        digest, expected_sha256, false, false, error, error_size);
}

int latc_tbset_prepare_discovery(const char *path, const char *source_path,
                                  CfgProgram *program, bool static_input,
                                  uint8_t digest[32],
                                  char *error, size_t error_size)
{
    return tbset_apply(path, source_path, program, true, NULL, NULL, NULL,
                        digest, NULL, true, static_input, error, error_size);
}

static int write_static_keys(const char *path, LatTbKeySet *set, uint32_t flags,
                             size_t *written, char *error, size_t error_size)
{
    if (lat_tb_key_set_sort_unique_mode(set, flags, error, error_size)) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                  0600);
    if (fd < 0) {
        if (error && error_size) {
            snprintf(error, error_size, "cannot open static TB key set: %s",
                     strerror(errno));
        }
        return -1;
    }
    int result = lat_tb_key_set_write_fd_mode(fd, set, flags, error, error_size);
    if (!result && fsync(fd)) {
        result = fail(error, error_size, "cannot synchronize static TB key set");
    }
    if (close(fd) && !result) {
        result = fail(error, error_size, "cannot close static TB key set");
    }
    if (!result && written) *written = set->count;
    return result;
}

int latc_tbset_write_static(const char *path, const char *source_path,
                            const CfgProgram *program, uint64_t sequence,
                            size_t *written, char *error, size_t error_size)
{
    uint64_t load_base;
    LatTbKeySet set = {.sequence = sequence};
    if (!path || !source_path || !program ||
        source_identity(source_path, set.source_sha256, &load_base, NULL,
                        error, error_size)) {
        return -1;
    }
    if (program->tb_count > LAT_AOT_V2_TBSET_RECORD_LIMIT) {
        return fail(error, error_size, "too many static CFG blocks");
    }
    set.count = program->tb_count;
    set.keys = set.count ? calloc(set.count, sizeof(*set.keys)) : NULL;
    if (set.count && !set.keys) {
        return fail(error, error_size,
                    "out of memory creating static TB key set");
    }
    size_t output = 0;
    size_t excluded = 0;
    ElfFile elf;
    elf_load(source_path, &elf);
    for (size_t i = 0; i < program->tb_count; i++) {
        if (program->tbs[i].start < load_base) {
            lat_tb_key_set_destroy(&set);
            elf_free(&elf);
            return fail(error, error_size,
                        "static CFG block precedes preferred guest base");
        }
        if (static_tb_requires_avx512(&elf, program->tbs[i].start)) {
            excluded++;
            continue;
        }
        uint64_t rva = program->tbs[i].start - load_base;
        set.keys[output++] = (LatTbKey) {
            .guest_rva = rva,
            .flags = CFG_TB_CODE64 | CFG_TB_PARALLEL,
        };
    }
    elf_free(&elf);
    set.count = output;
    if (excluded) {
        fprintf(stderr, "latc: static candidates excluded=%zu reason=build-disabled-avx512\n",
                excluded);
    }
    int result = write_static_keys(path, &set, CFG_TB_CODE64 | CFG_TB_PARALLEL,
                                   written, error, error_size);
    lat_tb_key_set_destroy(&set);
    return result;
}

typedef struct {
    const uint8_t *data;
    LatPeImageV2 image;
    bool pe32;
    GHashTable *seen;
    GArray *pending;
} PeStaticDiscovery;

static uint32_t pe_u32(const uint8_t *p)
{
    uint32_t value;
    memcpy(&value, p, sizeof(value));
    return GUINT32_FROM_LE(value);
}

static uint64_t pe_u64(const uint8_t *p)
{
    uint64_t value;
    memcpy(&value, p, sizeof(value));
    return GUINT64_FROM_LE(value);
}

static const uint8_t *pe_static_data(const PeStaticDiscovery *pe, uint64_t rva,
                                    size_t size)
{
    uint64_t offset;
    return lat_pe_image_data_offset_v2(&pe->image, rva, size, &offset) ?
           pe->data + offset : NULL;
}

static void pe_static_queue(PeStaticDiscovery *pe, uint64_t rva)
{
    if (!rva || rva >= pe->image.image_size ||
        g_hash_table_contains(pe->seen, GUINT_TO_POINTER((uint32_t)rva)) ||
        !lat_pe_image_exec_offset_v2(&pe->image, rva, NULL, NULL)) return;
    uint32_t next = rva;
    g_hash_table_add(pe->seen, GUINT_TO_POINTER(next));
    g_array_append_val(pe->pending, next);
}

static uint32_t pe_static_directory(const PeStaticDiscovery *pe, unsigned i,
                                    uint32_t *size)
{
    /* The PE parser already bounds the optional header and its directory count. */
    const uint8_t *optional = pe->data + pe->image.nt_offset + 24;
    unsigned offset = pe->pe32 ? 96 : 112;
    if (i >= pe_u32(optional + offset - 4)) return 0;
    const uint8_t *entry = optional + offset + i * 8;
    *size = pe_u32(entry + 4);
    return pe_u32(entry);
}

static void pe_static_roots(PeStaticDiscovery *pe)
{
    pe_static_queue(pe, pe->image.entry_rva);
    uint32_t size = 0, rva = pe_static_directory(pe, 0, &size);
    const uint8_t *dir = rva && size >= 40 ? pe_static_data(pe, rva, 40) : NULL;
    if (dir) {
        uint32_t count = pe_u32(dir + 20);
        uint64_t length = (uint64_t)count * 4;
        const uint8_t *table = length <= SIZE_MAX ?
            pe_static_data(pe, pe_u32(dir + 28), length) : NULL;
        for (uint32_t i = 0; table && i < count; i++) {
            uint32_t target = pe_u32(table + (size_t)i * 4);
            /* An RVA into the export directory denotes a forwarded name. */
            if (target < rva || target - rva >= size) pe_static_queue(pe, target);
        }
    }
    if (!pe->pe32) {
        rva = pe_static_directory(pe, 3, &size);
        dir = rva && size % 12 == 0 ? pe_static_data(pe, rva, size) : NULL;
        for (size_t i = 0; dir && i < size; i += 12) {
            uint32_t begin = pe_u32(dir + i), end = pe_u32(dir + i + 4);
            size_t available;
            if (end > begin && lat_pe_image_exec_offset_v2(&pe->image, begin, NULL,
                    &available) && end - begin <= available) pe_static_queue(pe, begin);
        }
    }
    rva = pe_static_directory(pe, 9, &size);
    size_t tls_size = pe->pe32 ? 24 : 40;
    dir = rva && size >= tls_size ? pe_static_data(pe, rva, tls_size) : NULL;
    if (!dir) return;
    uint64_t base = pe->image.preferred_base;
    uint64_t table = pe->pe32 ? pe_u32(dir + 12) : pe_u64(dir + 24);
    size_t ptr_size = pe->pe32 ? 4 : 8;
    if (!table || table < base || table - base >= pe->image.image_size) return;
    for (uint64_t at = table - base; at < pe->image.image_size; at += ptr_size) {
        const uint8_t *entry = pe_static_data(pe, at, ptr_size);
        uint64_t callback = !entry ? 0 : pe->pe32 ? pe_u32(entry) : pe_u64(entry);
        if (!callback || callback < base || callback - base >= pe->image.image_size) break;
        pe_static_queue(pe, callback - base);
    }
}

int latc_tbset_write_static_pe(const char *path, const char *source_path,
                              size_t *written, char *error, size_t error_size)
{
    g_autoptr(GMappedFile) file = g_mapped_file_new(source_path, FALSE, NULL);
    if (!file) return fail(error, error_size, "cannot map PE source");
    PeStaticDiscovery pe = { .data = (const uint8_t *)g_mapped_file_get_contents(file) };
    size_t size = g_mapped_file_get_length(file);
    if (lat_pe_image_parse_x86_v2(pe.data, size, &pe.image, error, error_size)) return -1;
    pe.pe32 = pe.image.machine == LAT_PE_MACHINE_I386;
    uint32_t flags = CFG_TB_PARALLEL | (pe.pe32 ? 0 : CFG_TB_CODE64);
    g_autoptr(GHashTable) seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_autoptr(GArray) pending = g_array_new(FALSE, FALSE, sizeof(uint32_t));
    g_autoptr(GArray) keys = g_array_new(FALSE, FALSE, sizeof(LatTbKey));
    pe.seen = seen;
    pe.pending = pending;
    pe_static_roots(&pe);
    for (guint i = 0; i < pending->len; i++) {
        uint32_t start = g_array_index(pending, uint32_t, i);
        uint64_t offset;
        size_t available;
        if (!lat_pe_image_exec_offset_v2(&pe.image, start, &offset, &available)) continue;
        const uint8_t *code = pe.data + offset;
        size_t cursor = 0;
        bool supported = true;
        for (unsigned n = 0; n < 254 && cursor < available; n++) {
            bool requires_avx512 = false;
            Insn in = pe.pe32 ? cfg_decode_insn32(code + cursor, available - cursor,
                pe.image.preferred_base + start + cursor, &requires_avx512) :
                cfg_decode_insn(code, available, start, cursor);
            if (!in.len || in.len > available - cursor ||
                (!pe.pe32 && !cfg_insn_valid(code + cursor, in.len))) {
                supported = false;
                break;
            }
            if (pe.pe32 ? requires_avx512 :
                    cfg_insn_requires_avx512(code + cursor, in.len)) supported = false;
            cursor += in.len;
            if (in.has_target) {
                uint64_t base = pe.pe32 ? pe.image.preferred_base : 0;
                if (in.target >= base) pe_static_queue(&pe, in.target - base);
            }
            if (in.kind == INSN_NORMAL) {
                if (n == 253) pe_static_queue(&pe, start + cursor);
                continue;
            }
            if (in.kind == INSN_CALL || in.kind == INSN_ICALL ||
                in.kind == INSN_JCC || in.kind == INSN_SYSCALL) {
                pe_static_queue(&pe, start + cursor);
            }
            break;
        }
        if (supported && cursor) {
            LatTbKey key = { .guest_rva = start, .flags = flags };
            g_array_append_val(keys, key);
        }
    }
    if (!keys->len) return fail(error, error_size, "no supported PE static candidates");
    LatTbKeySet set = { .count = keys->len, .keys = (LatTbKey *)keys->data };
    g_autoptr(LatFileDigest) sum = lat_file_digest_new();
    lat_file_digest_update(sum, pe.data, size);
    gsize length = sizeof(set.source_sha256);
    lat_file_digest_get(sum, set.source_sha256, &length);
    return write_static_keys(path, &set, flags, written, error, error_size);
}
