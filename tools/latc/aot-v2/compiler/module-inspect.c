#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "module-inspect.h"

#include "elf-validate.h"
#include "lat-tb-key-set.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static const Elf64_Shdr *find_section(const unsigned char *file,
                                      const Elf64_Ehdr *header,
                                      const char *names, size_t names_size,
                                      const char *wanted)
{
    const Elf64_Shdr *sections = (const void *)(file + header->e_shoff);
    for (uint16_t i = 0; i < header->e_shnum; i++) {
        if (sections[i].sh_name >= names_size) {
            return NULL;
        }
        const char *name = names + sections[i].sh_name;
        if (!memchr(name, '\0', names_size - sections[i].sh_name)) {
            return NULL;
        }
        if (!strcmp(name, wanted)) {
            return &sections[i];
        }
    }
    return NULL;
}

static int module_inspect_memory(const unsigned char *file, size_t size,
                                 LatAotModuleInfoV2 *info,
                                 char *error, size_t error_size)
{
    memset(info, 0, sizeof(*info));
    if (lat_aot_v2_elf_validate_memory(file, size, NULL, &info->note,
                                      error, error_size)) {
        return -1;
    }
    const Elf64_Ehdr *header = (const void *)file;
    if (header->e_shentsize != sizeof(Elf64_Shdr) || !header->e_shnum ||
        header->e_shstrndx >= header->e_shnum ||
        header->e_shoff > size || header->e_shoff % _Alignof(Elf64_Shdr) ||
        header->e_shnum > (size - header->e_shoff) / sizeof(Elf64_Shdr)) {
        return fail(error, error_size, "AOT section table is invalid");
    }
    const Elf64_Shdr *sections = (const void *)(file + header->e_shoff);
    const Elf64_Shdr *names_section = &sections[header->e_shstrndx];
    if (names_section->sh_offset > size ||
        names_section->sh_size > size - names_section->sh_offset) {
        return fail(error, error_size, "AOT section names are invalid");
    }
    const char *names = (const void *)(file + names_section->sh_offset);
    const Elf64_Shdr *text = find_section(file, header, names,
        names_section->sh_size, ".text.lat.tu");
    const Elf64_Shdr *tbs = find_section(file, header, names,
        names_section->sh_size, ".rodata.lat.tb");
    const Elf64_Shdr *maps = find_section(file, header, names,
        names_section->sh_size, ".rodata.lat.map");
    const Elf64_Shdr *slots = find_section(file, header, names,
        names_section->sh_size, ".rodata.lat.guest");
    const size_t tb_entry_size = info->note.module_flags &
        LAT_AOT_MODULE_COMPACT_TB_TABLE ?
        sizeof(LatAotTbCompactV1) : sizeof(LatAotTbV2);
    const size_t pc_map_size = lat_aot_pc_map_entry_size(info->note.module_flags);
    if (!text || !text->sh_size || !tbs || !tbs->sh_size ||
        tbs->sh_size % tb_entry_size || !maps || !pc_map_size ||
        maps->sh_size % pc_map_size || !slots ||
        ((info->note.module_flags & LAT_AOT_MODULE_SPLIT_PC_MAP) &&
         (maps->sh_addr % 8 || maps->sh_offset % 8)) ||
        slots->sh_size % sizeof(LatAotGuestSlotV2) ||
        text->sh_offset > size || text->sh_size > size - text->sh_offset ||
        tbs->sh_offset > size || tbs->sh_size > size - tbs->sh_offset ||
        maps->sh_offset > size || maps->sh_size > size - maps->sh_offset ||
        slots->sh_offset > size || slots->sh_size > size - slots->sh_offset ||
        ((info->note.module_flags & LAT_AOT_MODULE_PRECISE_PC_MAP) &&
         !maps->sh_size)) {
        return fail(error, error_size, "AOT module sections are incomplete");
    }
    info->text_size = text->sh_size;
    info->tb_count = tbs->sh_size / tb_entry_size;
    info->pc_map_count = maps->sh_size / pc_map_size;
    info->guest_slot_records = slots->sh_size / sizeof(LatAotGuestSlotV2);
    return 0;
}

static GMappedFile *module_map_fd(int fd, char *error, size_t error_size)
{
    struct stat status;
    if (fstat(fd, &status) || status.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        fail(error, error_size, "cannot stat AOT ELF");
        return NULL;
    }
    if (!S_ISREG(status.st_mode) || (status.st_mode & (S_IWGRP | S_IWOTH))) {
        fail(error, error_size, "AOT ELF permissions are unsafe");
        return NULL;
    }
    GError *mapping_error = NULL;
    GMappedFile *mapping = g_mapped_file_new_from_fd(fd, FALSE, &mapping_error);
    if (!mapping) {
        fail(error, error_size, "cannot map AOT module: %s",
             mapping_error ? mapping_error->message : "unknown error");
        g_clear_error(&mapping_error);
    }
    return mapping;
}

static GMappedFile *module_map(const char *path, char *error, size_t error_size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        fail(error, error_size, "cannot open AOT module: %s", strerror(errno));
        return NULL;
    }
    GMappedFile *mapping = module_map_fd(fd, error, error_size);
    close(fd);
    return mapping;
}

int lat_aot_v2_module_inspect_file(const char *path,
                                   LatAotModuleInfoV2 *info,
                                   char *error, size_t error_size)
{
    if (!path || !info) {
        return fail(error, error_size, "invalid module inspection arguments");
    }
    GMappedFile *mapping = module_map(path, error, error_size);
    if (!mapping) {
        return -1;
    }
    int result = module_inspect_memory(
        (const void *)g_mapped_file_get_contents(mapping),
        g_mapped_file_get_length(mapping), info, error, error_size);
    g_mapped_file_unref(mapping);
    return result;
}

int lat_aot_v2_module_validate_tbset_file(const char *path,
                                          const char *tbset_path,
                                          char *error,
                                          size_t error_size)
{
    LatAotModuleInfoV2 info;
    return lat_aot_v2_module_inspect_and_validate_tbset_file(
        path, tbset_path, &info, error, error_size);
}

typedef struct ModuleTbView {
    GMappedFile *mapping;
    const unsigned char *records;
    size_t count;
    bool compact;
} ModuleTbView;

static inline void module_tb_at(const ModuleTbView *view, size_t index,
                                LatAotTbV2 *tb)
{
    if (view->compact) {
        LatAotTbCompactV1 compact;
        memcpy(&compact, view->records + index * sizeof(compact),
               sizeof(compact));
        *tb = (LatAotTbV2) {
            .guest_rva = compact.guest_rva,
            .host_offset = compact.host_offset,
            .host_size = compact.host_size,
            .flags = compact.flags,
        };
    } else {
        memcpy(tb, view->records + index * sizeof(*tb), sizeof(*tb));
    }
}

static int module_tb_key_compare(const LatAotTbV2 *a, const LatAotTbV2 *b)
{
    if (a->guest_rva != b->guest_rva) {
        return a->guest_rva < b->guest_rva ? -1 : 1;
    }
    return a->flags < b->flags ? -1 : a->flags > b->flags;
}

/* Aggregate module coverage is not a bounded compiler request. Keep the
 * validated sorted table mapped instead of exporting every key to a TB set. */
static int module_tb_view_init(GMappedFile *mapping, LatAotModuleInfoV2 *info,
                               ModuleTbView *view, bool check_order,
                               char *error, size_t error_size)
{
    memset(view, 0, sizeof(*view));
    if (!mapping) {
        return -1;
    }
    const unsigned char *file =
        (const void *)g_mapped_file_get_contents(mapping);
    size_t size = g_mapped_file_get_length(mapping);
    if (module_inspect_memory(file, size, info, error, error_size)) {
        goto failed;
    }
    const Elf64_Ehdr *header = (const void *)file;
    const Elf64_Shdr *sections = (const void *)(file + header->e_shoff);
    const Elf64_Shdr *names_section = &sections[header->e_shstrndx];
    const char *names = (const void *)(file + names_section->sh_offset);
    const Elf64_Shdr *section = find_section(file, header, names,
        names_section->sh_size, ".rodata.lat.tb");
    *view = (ModuleTbView) {
        .mapping = mapping,
        .records = file + section->sh_offset,
        .compact = info->note.module_flags & LAT_AOT_MODULE_COMPACT_TB_TABLE,
        .count = section->sh_size / (info->note.module_flags &
            LAT_AOT_MODULE_COMPACT_TB_TABLE ? sizeof(LatAotTbCompactV1) :
            sizeof(LatAotTbV2)),
    };
    LatAotTbV2 previous = {0};
    const uint32_t flags = lat_aot_module_tb_flags(info->note.module_flags);
    for (size_t i = 0; check_order && i < view->count; i++) {
        LatAotTbV2 tb;
        module_tb_at(view, i, &tb);
        if (tb.flags != flags ||
            (i && module_tb_key_compare(&previous, &tb) >= 0)) {
            fail(error, error_size, "AOT TB key %zu is invalid or unordered", i);
            goto failed;
        }
        previous = tb;
    }
    return 0;
failed:
    g_mapped_file_unref(mapping);
    memset(view, 0, sizeof(*view));
    return -1;
}

static int module_tb_view_open(const char *path, LatAotModuleInfoV2 *info,
                               ModuleTbView *view, char *error, size_t error_size)
{
    return module_tb_view_init(module_map(path, error, error_size),
                               info, view, true, error, error_size);
}

static const Elf64_Shdr *metadata_section(const unsigned char *file, size_t size,
                                         const char *name)
{
    const Elf64_Ehdr *header = (const void *)file;
    const Elf64_Shdr *sections = (const void *)(file + header->e_shoff);
    const Elf64_Shdr *names = &sections[header->e_shstrndx];
    const char *strings = (const void *)(file + names->sh_offset);
    const Elf64_Shdr *found = NULL;
    for (size_t i = 0; i < header->e_shnum; i++) {
        const Elf64_Shdr *section = &sections[i];
        if (section->sh_name >= names->sh_size ||
            !memchr(strings + section->sh_name, 0,
                    names->sh_size - section->sh_name)) {
            return NULL;
        }
        if (strcmp(strings + section->sh_name, name)) continue;
        if (found || section->sh_type != SHT_PROGBITS || section->sh_flags ||
            section->sh_offset > size || section->sh_size > size - section->sh_offset) {
            return NULL;
        }
        found = section;
    }
    return found;
}

static inline bool requested_tb_matches(const LatAotTbV2 *tb,
                                        const LatTbKey *key, uint64_t text_size)
{
    return tb->guest_rva == key->guest_rva && tb->host_size &&
        tb->host_offset < text_size &&
        tb->host_size <= text_size - tb->host_offset;
}

static int inspect_exact_request(const ModuleTbView *actual,
                                 const unsigned char *records,
                                 uint64_t text_size, uint32_t flags,
                                 char *error, size_t error_size)
{
    uint64_t previous_rva = 0;

    for (size_t i = 0; i < actual->count; i++) {
        LatAotTbV2 tb;
        LatTbKey key;
        module_tb_at(actual, i, &tb);
        memcpy(&key, records + i * sizeof(key), sizeof(key));
        if (tb.flags != flags || (i && tb.guest_rva <= previous_rva)) {
            return fail(error, error_size,
                        "AOT TB key %zu is invalid or unordered", i);
        }
        if (key.reserved || key.flags != flags) {
            return fail(error, error_size,
                        "single-generation request keys are invalid or unordered");
        }
        if (!requested_tb_matches(&tb, &key, text_size)) {
            return fail(error, error_size,
                        "single-generation requested TB is absent from module");
        }
        previous_rva = tb.guest_rva;
    }
    return 0;
}

static int inspect_single_fd(
    int fd, const LatAotExpectedV2 *expected, const uint8_t module_sha256[32],
    const uint8_t config_sha256[32], uint64_t sequence,
    LatAotModuleInfoV2 *info, LatTbKeySet *published, uint8_t *actual_sha256,
    const uint8_t *verified_sha256, LatAotVerifiedTbRangeV2 *verified_tb,
    char *error, size_t error_size)
{
    if (verified_tb) {
        *verified_tb = (LatAotVerifiedTbRangeV2){0};
    }
    if (!expected || (!module_sha256 && !actual_sha256) || !config_sha256 ||
        !sequence || !info) {
        return fail(error, error_size, "invalid single-generation module arguments");
    }
    if (published) {
        *published = (LatTbKeySet){0};
    }
    ModuleTbView actual;
    if (module_tb_view_init(module_map_fd(fd, error, error_size), info, &actual,
                            false, error, error_size)) {
        return -1;
    }
    int result = -1;
    bool preverified = verified_sha256 != NULL;
    const unsigned char *file = (const void *)g_mapped_file_get_contents(actual.mapping);
    size_t size = g_mapped_file_get_length(actual.mapping);
    if (memcmp(info->note.source_sha256, expected->source_sha256, 32) ||
        memcmp(info->note.codegen_id, expected->codegen_id, 32) ||
        (info->note.required_features & ~expected->available_features)) {
        fail(error, error_size, "single-generation module identity mismatch");
        goto out;
    }
    uint8_t digest[32];
    if (!verified_sha256) {
        gsize length = sizeof(digest);
        LatFileDigest *sum = lat_file_digest_new();
        for (size_t offset = 0; offset < size;) {
            size_t chunk = MIN(size - offset, 1024 * 1024);
            lat_file_digest_update(sum, file + offset, chunk);
            offset += chunk;
        }
        lat_file_digest_get(sum, digest, &length);
        lat_file_digest_free(sum);
        verified_sha256 = digest;
    }
    if (module_sha256 && memcmp(verified_sha256, module_sha256, sizeof(digest))) {
        fail(error, error_size, "single-generation module digest mismatch");
        goto out;
    }

    const Elf64_Shdr *config = metadata_section(file, size, LAT_SINGLE_CONFIG_SECTION);
    if (!config || config->sh_size != 32 ||
        memcmp(file + config->sh_offset, config_sha256, 32)) {
        fail(error, error_size, "single-generation module configuration mismatch");
        goto out;
    }
    const Elf64_Shdr *request = metadata_section(file, size, LAT_SINGLE_REQUEST_SECTION);
    LatTbKeyFileHeader keys;
    if (!request || request->sh_size < sizeof(keys)) {
        fail(error, error_size, "single-generation request section is invalid");
        goto out;
    }
    memcpy(&keys, file + request->sh_offset, sizeof(keys));
    if (memcmp(keys.magic, LAT_TB_KEY_SET_MAGIC, sizeof(keys.magic)) ||
        keys.version != LAT_TB_KEY_SET_VERSION || keys.header_size != sizeof(keys) ||
        memcmp(keys.source_sha256, expected->source_sha256, 32) ||
        keys.sequence != sequence || keys.record_count > actual.count ||
        (request->sh_size - sizeof(keys)) % sizeof(LatTbKey) ||
        keys.record_count != (request->sh_size - sizeof(keys)) / sizeof(LatTbKey)) {
        fail(error, error_size, "single-generation request header is invalid");
        goto out;
    }
    const unsigned char *records = file + request->sh_offset + sizeof(keys);
    const uint32_t flags = lat_aot_module_tb_flags(info->note.module_flags);
    if (keys.record_count == actual.count) {
        /* Equal counts force a one-to-one match of the two sorted tables. */
        if (inspect_exact_request(&actual, records, info->text_size, flags,
                                  error, error_size)) {
            goto out;
        }
        goto export_request;
    }
    size_t matched = 0;
    LatTbKey key;
    uint64_t previous_rva = 0;
    if (keys.record_count) {
        memcpy(&key, records, sizeof(key));
    }
    for (size_t i = 0; i < actual.count; i++) {
        LatAotTbV2 tb;
        module_tb_at(&actual, i, &tb);
        if (tb.flags != flags || (i && tb.guest_rva <= previous_rva)) {
            fail(error, error_size, "AOT TB key %zu is invalid or unordered", i);
            goto out;
        }
        previous_rva = tb.guest_rva;
        if (matched == keys.record_count || tb.guest_rva < key.guest_rva) {
            continue;
        }
        if (key.reserved || key.flags != flags) {
            fail(error, error_size, "single-generation request keys are invalid or unordered");
            goto out;
        }
        if (!requested_tb_matches(&tb, &key, info->text_size)) {
            fail(error, error_size, "single-generation requested TB is absent from module");
            goto out;
        }
        if (++matched < keys.record_count) {
            memcpy(&key, records + matched * sizeof(key), sizeof(key));
            if (key.guest_rva <= tb.guest_rva) {
                fail(error, error_size, "single-generation request keys are invalid or unordered");
                goto out;
            }
        }
    }
    if (matched != keys.record_count) {
        fail(error, error_size, "single-generation requested TB is absent from module");
        goto out;
    }
export_request:
    if (published) {
        published->keys = keys.record_count ? g_try_new(LatTbKey, keys.record_count) : NULL;
        if (keys.record_count && !published->keys) {
            fail(error, error_size, "cannot allocate published request keys");
            goto out;
        }
        published->count = keys.record_count;
        published->sequence = sequence;
        memcpy(published->source_sha256, keys.source_sha256, 32);
        if (published->count) {
            memcpy(published->keys, records, published->count * sizeof(*published->keys));
        }
    }
    if (actual_sha256) memcpy(actual_sha256, verified_sha256, sizeof(digest));
    if (verified_tb && preverified && keys.record_count == actual.count) {
        *verified_tb = (LatAotVerifiedTbRangeV2) {
            .file_offset = actual.records - file,
            .size = actual.count * (actual.compact ?
                sizeof(LatAotTbCompactV1) : sizeof(LatAotTbV2)),
            .text_size = info->text_size,
            .module_flags = info->note.module_flags,
        };
    }
    result = 0;
out:
    g_mapped_file_unref(actual.mapping);
    return result;
}

int lat_aot_v2_module_inspect_single_fd(
    int fd, const LatAotExpectedV2 *expected, const uint8_t module_sha256[32],
    const uint8_t config_sha256[32], uint64_t sequence,
    LatAotModuleInfoV2 *info, LatTbKeySet *published, char *error, size_t error_size)
{
    return inspect_single_fd(fd, expected, module_sha256, config_sha256, sequence,
                             info, published, NULL, NULL, NULL, error, error_size);
}

int lat_aot_v2_module_inspect_single_preverified_fd(
    int fd, const LatAotExpectedV2 *expected, const uint8_t module_sha256[32],
    const uint8_t verified_sha256[32], const uint8_t config_sha256[32],
    uint64_t sequence, LatAotModuleInfoV2 *info, LatTbKeySet *published,
    LatAotVerifiedTbRangeV2 *verified_tb, char *error, size_t error_size)
{
    return inspect_single_fd(fd, expected, module_sha256, config_sha256, sequence,
                             info, published, NULL, verified_sha256,
                             verified_tb, error, error_size);
}

int lat_aot_v2_module_inspect_single_candidate_fd(
    int fd, const LatAotExpectedV2 *expected, const uint8_t config_sha256[32],
    uint64_t sequence, LatAotModuleInfoV2 *info, LatTbKeySet *published,
    uint8_t module_sha256[32], char *error, size_t error_size)
{
    return inspect_single_fd(fd, expected, NULL, config_sha256, sequence,
                             info, published, module_sha256, NULL,
                             NULL, error, error_size);
}

int lat_aot_v2_module_read_tbset_file(
    const char *path, LatAotModuleInfoV2 *info, LatTbKeySet *keys,
    char *error, size_t error_size)
{
    if (!path || !info || !keys) {
        return fail(error, error_size, "invalid module key export arguments");
    }
    memset(keys, 0, sizeof(*keys));
    ModuleTbView view;
    if (module_tb_view_open(path, info, &view, error, error_size)) {
        return -1;
    }
    if (view.count > LAT_AOT_V2_TBSET_RECORD_LIMIT) {
        g_mapped_file_unref(view.mapping);
        return fail(error, error_size, "module exceeds TB key-set export limit");
    }
    size_t count = view.count;
    keys->keys = g_try_new(LatTbKey, count);
    if (count && !keys->keys) {
        g_mapped_file_unref(view.mapping);
        return fail(error, error_size, "cannot allocate module TB keys");
    }
    memcpy(keys->source_sha256, info->note.source_sha256, 32);
    for (size_t i = 0; i < count; i++) {
        LatAotTbV2 tb;
        module_tb_at(&view, i, &tb);
        keys->keys[i] = (LatTbKey) {
            .guest_rva = tb.guest_rva, .flags = tb.flags,
        };
    }
    keys->count = count;
    g_mapped_file_unref(view.mapping);
    return 0;
}

int lat_aot_v2_module_validate_replacement_file(
    const char *previous, const char *replacement,
    char *error, size_t error_size)
{
    LatAotModuleInfoV2 old_info, new_info;
    ModuleTbView old = {0}, next = {0};
    int result = -1;
    if (module_tb_view_open(previous, &old_info, &old, error, error_size) ||
        module_tb_view_open(replacement, &new_info, &next, error, error_size)) {
        goto out;
    }
    if (memcmp(old_info.note.source_sha256, new_info.note.source_sha256, 32) ||
        memcmp(old_info.note.codegen_id, new_info.note.codegen_id, 32)) {
        fail(error, error_size,
             "replacement source or codegen identity mismatch");
        goto out;
    }
    size_t missing = 0, j = 0;
    LatAotTbV2 first = {0};
    for (size_t i = 0; i < old.count; i++) {
        LatAotTbV2 wanted, candidate;
        module_tb_at(&old, i, &wanted);
        while (j < next.count) {
            module_tb_at(&next, j, &candidate);
            if (module_tb_key_compare(&candidate, &wanted) >= 0) break;
            j++;
        }
        if (j == next.count || module_tb_key_compare(&candidate, &wanted)) {
            if (!missing++) first = wanted;
        }
    }
    if (missing) {
        fail(error, error_size,
             "replacement loses module coverage: missing=%zu "
             "first_missing_rva=0x%" PRIx64 " flags=0x%x",
             missing, first.guest_rva, first.flags);
        goto out;
    }
    result = 0;
out:
    if (old.mapping) g_mapped_file_unref(old.mapping);
    if (next.mapping) g_mapped_file_unref(next.mapping);
    return result;
}

static int module_missing_tbset(
    GMappedFile *mapping, const char *tbset_path, LatAotModuleInfoV2 *info,
    LatTbKeySet *missing, size_t *requested_count,
    char *error, size_t error_size)
{
    memset(missing, 0, sizeof(*missing));
    LatTbKeySet tbset = {0};
    ModuleTbView actual;
    if (module_tb_view_init(mapping, info, &actual, true, error, error_size)) {
        return -1;
    }
    if (lat_tb_key_set_read_file_mode(tbset_path, info->note.source_sha256,
            NULL, lat_aot_module_tb_flags(info->note.module_flags), &tbset,
            error, error_size)) {
        g_mapped_file_unref(actual.mapping);
        return -1;
    }
    if (requested_count) *requested_count = tbset.count;
    memcpy(missing->source_sha256, tbset.source_sha256, 32);
    missing->sequence = tbset.sequence;
    missing->keys = g_try_new(LatTbKey, tbset.count);
    if (tbset.count && !missing->keys) {
        lat_tb_key_set_destroy(&tbset);
        g_mapped_file_unref(actual.mapping);
        return fail(error, error_size, "cannot allocate missing module TB keys");
    }
    size_t j = 0;
    for (size_t i = 0; i < tbset.count; i++) {
        LatAotTbV2 wanted = {.guest_rva = tbset.keys[i].guest_rva,
                             .flags = tbset.keys[i].flags};
        LatAotTbV2 candidate;
        while (j < actual.count) {
            module_tb_at(&actual, j, &candidate);
            if (module_tb_key_compare(&candidate, &wanted) >= 0) break;
            j++;
        }
        if (j == actual.count || module_tb_key_compare(&candidate, &wanted)) {
            missing->keys[missing->count++] = tbset.keys[i];
        }
    }
    lat_tb_key_set_destroy(&tbset);
    g_mapped_file_unref(actual.mapping);
    return 0;
}

int lat_aot_v2_module_missing_tbset_file(
    const char *path, const char *tbset_path, LatAotModuleInfoV2 *info,
    LatTbKeySet *missing, char *error, size_t error_size)
{
    if (!path || !tbset_path || !info || !missing) {
        return fail(error, error_size,
                    "invalid missing module TB set arguments");
    }
    return module_missing_tbset(module_map(path, error, error_size),
                                tbset_path, info, missing, NULL, error, error_size);
}

static int module_validate_tbset(
    GMappedFile *mapping, const char *tbset_path, LatAotModuleInfoV2 *info,
    char *error, size_t error_size)
{
    LatTbKeySet missing = {0};
    size_t requested = 0;
    if (module_missing_tbset(mapping, tbset_path, info, &missing,
                             &requested, error, error_size)) {
        return -1;
    }
    int result = 0;
    if (missing.count) {
        result = fail(error, error_size,
                      "TB set is not fully covered: covered=%zu total=%zu "
                      "first_missing_rva=0x%" PRIx64 " flags=0x%x",
                      requested - missing.count, requested,
                      missing.keys[0].guest_rva, missing.keys[0].flags);
    }
    lat_tb_key_set_destroy(&missing);
    return result;
}

int lat_aot_v2_module_inspect_and_validate_tbset_file(
    const char *path, const char *tbset_path, LatAotModuleInfoV2 *info,
    char *error, size_t error_size)
{
    return module_validate_tbset(module_map(path, error, error_size),
                                 tbset_path, info, error, error_size);
}

int lat_aot_v2_module_validate_tbset_fd(int fd, const char *tbset_path,
                                       char *error, size_t error_size)
{
    LatAotModuleInfoV2 info;
    return module_validate_tbset(module_map_fd(fd, error, error_size),
                                 tbset_path, &info, error, error_size);
}
