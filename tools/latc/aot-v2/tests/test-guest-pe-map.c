#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "guest-pe-map.h"
#include "pe-fixture.h"
#include "pe-image.h"

#include <assert.h>
#include <fcntl.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int temporary_fd(void)
{
    const char *temporary = getenv("TMPDIR");
    char *directory = temporary ? g_strdup(temporary) :
                                 g_build_filename(getenv("HOME"), "tmp", NULL);
    char *path = g_build_filename(directory, "latc-pe-map-XXXXXX", NULL);
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(!unlink(path));
    g_free(path);
    g_free(directory);
    return fd;
}

static void store(int fd, const uint8_t *data, size_t size)
{
    assert(!ftruncate(fd, size));
    assert(pwrite(fd, data, size, 0) == (ssize_t)size);
}

static void highlow_relocations(void)
{
    uint8_t table[24] = {0};
    LatPeImageV2 image = {
        .machine = LAT_PE_MACHINE_I386,
        .image_size = 0x4000,
        .relocation_size = sizeof(table),
    };
    LatPeHighlowCursorV2 cursor;
    uint32_t rva;
    write32(table, 0x1000);
    write32(table + 4, 12);
    write16(table + 8, 0x3fff);
    write32(table + 12, 0x2000);
    write32(table + 16, 12);
    write16(table + 20, 0x3003);
    assert(lat_pe_highlow_begin_v2(&cursor, &image, table, sizeof(table)));
    assert(lat_pe_highlow_next_v2(&cursor, &rva) == 1 && rva == 0x1fff);
    assert(lat_pe_highlow_next_v2(&cursor, &rva) == 1 && rva == 0x2003);
    assert(!lat_pe_highlow_next_v2(&cursor, &rva));

    assert(!lat_pe_highlow_begin_v2(&cursor, &image, table, sizeof(table) - 1));
    image.machine = LAT_PE_MACHINE_AMD64;
    assert(!lat_pe_highlow_begin_v2(&cursor, &image, table, sizeof(table)));
    image.machine = LAT_PE_MACHINE_I386;
    write16(table + 20, 0x3002);
    assert(lat_pe_highlow_begin_v2(&cursor, &image, table, sizeof(table)));
    assert(lat_pe_highlow_next_v2(&cursor, &rva) == 1);
    assert(lat_pe_highlow_next_v2(&cursor, &rva) == -1);
    write16(table + 8, 0xa020);
    assert(lat_pe_highlow_begin_v2(&cursor, &image, table, sizeof(table)));
    assert(lat_pe_highlow_next_v2(&cursor, &rva) == -1);
    write16(table + 8, 0x3ffe);
    write32(table, 0x3000);
    assert(lat_pe_highlow_begin_v2(&cursor, &image, table, sizeof(table)));
    assert(lat_pe_highlow_next_v2(&cursor, &rva) == -1);
    write32(table, 0x1000);
    write32(table + 4, 28);
    assert(lat_pe_highlow_begin_v2(&cursor, &image, table, sizeof(table)));
    assert(lat_pe_highlow_next_v2(&cursor, &rva) == -1);
}

static void image_parser(int fd, uint8_t data[FIXTURE_SIZE])
{
    LatPeImageV2 memory, file;
    char error[256];
    assert(!lat_pe_image_parse_v2(data, FIXTURE_SIZE, &memory,
                                 error, sizeof(error)));
    assert(!lat_pe_image_read_fd_v2(fd, &file, error, sizeof(error)));
    assert(!lat_pe_image_parse_x86_v2(data, FIXTURE_SIZE, &memory,
                                     error, sizeof(error)));
    assert(memory.machine == LAT_PE_MACHINE_AMD64 &&
           memory.machine == file.machine &&
           memory.preferred_base == file.preferred_base &&
           memory.section_count == file.section_count);
    assert(memory.relocation_rva == 0x3000 &&
           memory.relocation_size == 12);
    assert(lat_pe_image_has_magic_fd_v2(fd));
    uint64_t offset;
    size_t available;
    assert(lat_pe_image_exec_offset_v2(&memory, 0x2020, &offset, &available));
    assert(offset == 0x420 && available == 0x160);
    assert(lat_pe_image_data_offset_v2(&memory, 0x3020, 8, &offset));
    assert(offset == 0x620);
    assert(lat_pe_image_data_offset_v2(&memory, 0, 0x40, &offset));
    assert(offset == 0);
    assert(!lat_pe_image_data_offset_v2(&memory, 0x5000, 1, NULL));
    assert(lat_pe_image_exec_offset_v2(&memory, 0x41ff, &offset, &available));
    assert(offset == 0x9ff && available == 1);
    assert(!lat_pe_image_exec_offset_v2(&memory, 0x4200, NULL, NULL));
    assert(!lat_pe_image_exec_offset_v2(&memory, 0x2180, NULL, NULL));
    assert(!lat_pe_image_exec_offset_v2(&memory, 0x3000, NULL, NULL));

    uint8_t runtime_jump[LAT_PE_RUNTIME_JUMP_SIZE] = {
        0x48, 0xb8, 0x00, 0x00, 0x00, 0x40, 0x01, 0x00,
        0x00, 0x00, 0xff, 0xe0, 0x00, 0x00, 0x00, 0x00,
    };
    uint64_t runtime_target = 0;
    assert(lat_pe_runtime_jump_v2(runtime_jump, sizeof(runtime_jump),
                                  &runtime_target));
    assert(runtime_target == UINT64_C(0x140000000));
    runtime_jump[12] = 0xcc;
    assert(!lat_pe_runtime_jump_v2(runtime_jump, sizeof(runtime_jump), NULL));
    runtime_jump[12] = 0;
    runtime_jump[11] = 0xc3;
    assert(!lat_pe_runtime_jump_v2(runtime_jump, sizeof(runtime_jump), NULL));
    assert(!lat_pe_runtime_jump_v2(runtime_jump,
                                   sizeof(runtime_jump) - 1, NULL));

    for (size_t size = 0; size < FIXTURE_SIZE; size++) {
        assert(lat_pe_image_parse_v2(data, size, &file, error, sizeof(error)) ==
               (size < 0xa00 ? -1 : 0));
    }
}

static void image_parser_pe32(int fd)
{
    enum { OPTIONAL_SIZE = 224, DIRECTORIES = 96 };
    uint8_t data[FIXTURE_SIZE];
    uint8_t *optional = data + OPTIONAL_OFFSET;
    LatPeImageV2 image, file;
    char error[256];
    uint64_t offset;
    size_t available;

    build_pe_fixture(data);
    memmove(optional + OPTIONAL_SIZE, data + SECTION_OFFSET, 3 * 40);
    memset(optional + DIRECTORIES, 0, OPTIONAL_SIZE - DIRECTORIES);
    write16(data + NT_OFFSET + 4, LAT_PE_MACHINE_I386);
    write16(data + NT_OFFSET + 20, OPTIONAL_SIZE);
    write16(optional, 0x10b);
    write32(optional + 24, 0x3000); /* BaseOfData, not ImageBase. */
    write32(optional + 28, 0x400000);
    write32(optional + DIRECTORIES - 4, 16);
    write32(optional + DIRECTORIES + 5 * 8, 0x3000);
    write32(optional + DIRECTORIES + 5 * 8 + 4, 12);
    write16(data + 0x608, 0x3020);
    store(fd, data, sizeof(data));

    assert(!lat_pe_image_parse_x86_v2(data, sizeof(data), &image,
                                     error, sizeof(error)));
    assert(!lat_pe_image_read_x86_fd_v2(fd, &file, error, sizeof(error)));
    assert(image.machine == LAT_PE_MACHINE_I386 && file.machine == image.machine);
    assert(image.preferred_base == 0x400000 && file.preferred_base == 0x400000);
    assert(image.entry_rva == 0x2020 && image.section_count == 3);
    assert(image.relocation_rva == 0x3000 && image.relocation_size == 12);
    LatGuestPeInfoV2 mapped;
    struct stat st;
    assert(!lat_guest_pe_inspect_image_v2(fd, 0x400000, 0x5000, &mapped, &st,
                                          NULL, 0));
    assert(mapped.machine == LAT_PE_MACHINE_I386 && mapped.exec_range_count == 2);
    assert(!lat_guest_pe_inspect_mapping_v2(fd, 0x402000, 0x200, 0x400,
                                            &mapped, &st, NULL, 0));
    assert(mapped.machine == LAT_PE_MACHINE_I386 && mapped.guest_base == 0x400000);
    LatGuestPeTrackerV2 *tracker = lat_guest_pe_tracker_new_v2();
    lat_guest_pe_tracker_note_v2(tracker, &mapped);
    LatGuestPeSourceV2 source;
    assert(lat_guest_pe_tracker_lookup_v2(tracker, 0x402020, &source));
    assert(source.machine == LAT_PE_MACHINE_I386 && source.rva == 0x2020);
    lat_guest_pe_tracker_free_v2(tracker);
    assert(!lat_guest_pe_inspect_image_v2(fd, 0x410000, 0x5000, &mapped, &st,
                                          NULL, 0));
    assert(mapped.guest_base == 0x410000 && mapped.preferred_base == 0x400000);
    assert(!lat_guest_pe_inspect_mapping_v2(fd, 0x412000, 0x200, 0x400,
                                            &mapped, &st, NULL, 0));
    assert(mapped.guest_base == 0x410000 && mapped.exec_ranges[0].begin == 0x412000);
    assert(lat_guest_pe_inspect_image_v2(fd, 0xffffc000, 0x5000, &mapped, &st,
                                         NULL, 0) == -1);
    assert(lat_guest_pe_inspect_mapping_v2(fd, UINT64_C(0x100002000), 0x200,
                                           0x400, &mapped, &st, NULL, 0) == -1);
    write32(optional + DIRECTORIES + 5 * 8 + 4, 0);
    store(fd, data, sizeof(data));
    assert(lat_guest_pe_inspect_image_v2(fd, 0x410000, 0x5000, &mapped, &st,
                                         NULL, 0) == -1);
    write32(optional + DIRECTORIES + 5 * 8 + 4, 12);
    store(fd, data, sizeof(data));
    assert(lat_pe_image_exec_offset_v2(&image, 0x2020, &offset, &available));
    assert(offset == 0x420 && available == 0x160);
    assert(!lat_pe_image_exec_offset_v2(&image, 0x3000, NULL, NULL));
    assert(lat_pe_image_parse_v2(data, sizeof(data), &image, NULL, 0) == -1);
    assert(lat_pe_image_read_fd_v2(fd, &file, NULL, 0) == -1);

    write16(optional, 0x20b);
    assert(lat_pe_image_parse_x86_v2(data, sizeof(data), &image, NULL, 0) == -1);
    write16(optional, 0x10b);
    write16(data + NT_OFFSET + 4, LAT_PE_MACHINE_AMD64);
    assert(lat_pe_image_parse_x86_v2(data, sizeof(data), &image, NULL, 0) == -1);
    write16(data + NT_OFFSET + 4, LAT_PE_MACHINE_I386);
    write32(optional + DIRECTORIES - 4, 17);
    assert(lat_pe_image_parse_x86_v2(data, sizeof(data), &image, NULL, 0) == -1);
    write32(optional + DIRECTORIES - 4, 16);
    write32(optional + 28, 0xffffb000);
    assert(!lat_pe_image_parse_x86_v2(data, sizeof(data), &image, NULL, 0));
    write32(optional + 28, 0xffffb001);
    assert(lat_pe_image_parse_x86_v2(data, sizeof(data), &image, NULL, 0) == -1);
    write32(optional + 28, 0x400000);

    memmove(optional + DIRECTORIES, optional + OPTIONAL_SIZE, 3 * 40);
    write32(optional + DIRECTORIES - 4, 0);
    write16(data + NT_OFFSET + 20, DIRECTORIES - 1);
    assert(lat_pe_image_parse_x86_v2(data, sizeof(data), &image, NULL, 0) == -1);
    write16(data + NT_OFFSET + 20, DIRECTORIES);
    assert(!lat_pe_image_parse_x86_v2(data, sizeof(data), &image, NULL, 0));
    assert(!image.relocation_rva && !image.relocation_size);
    assert(lat_pe_image_parse_x86_v2(data, 0x9ff, &image, NULL, 0) == -1);
    assert(!lat_pe_image_parse_x86_v2(data, 0xa00, &image, NULL, 0));
}

static LatGuestPeInfoV2 inspect(int fd, uint64_t start, uint64_t size,
                                uint64_t offset)
{
    LatGuestPeInfoV2 info;
    char error[256];
    struct stat file_stat;
    int result = lat_guest_pe_inspect_mapping_v2(fd, start, size, offset,
                                                 &info, &file_stat,
                                                 error, sizeof(error));
    if (!result) {
        result = lat_guest_pe_identify_v2(fd, &file_stat, NULL, &info,
                                           error, sizeof(error));
    }
    if (result) {
        fprintf(stderr, "unexpected PE rejection: %s\n", error);
    }
    assert(!result);
    return info;
}

static void rejects(int fd, uint64_t start, uint64_t size, uint64_t offset)
{
    LatGuestPeInfoV2 info;
    memset(&info, 0x5a, sizeof(info));
    LatGuestPeInfoV2 before = info;
    char error[256] = {0};
    struct stat file_stat;
    assert(lat_guest_pe_inspect_mapping_v2(fd, start, size, offset,
                                           &info, &file_stat,
                                           error, sizeof(error)) == -1);
    assert(error[0]);
    assert(!memcmp(&info, &before, sizeof(info)));
}

static void mapped_sources(int fd, uint8_t data[FIXTURE_SIZE])
{
    const uint64_t base1 = UINT64_C(0x140000000);
    const uint64_t base2 = UINT64_C(0x7f1000000000);
    LatGuestPeInfoV2 first = inspect(fd, base1 + 0x2000, 0x200, 0x400);
    assert(first.guest_base == base1);
    assert(first.preferred_base == base1 && first.entry_rva == 0x2020);
    assert(first.image_size == 0x5000 && first.nt_offset == NT_OFFSET);
    assert(first.exec_range_count == 1);
    assert(first.exec_ranges[0].begin == base1 + 0x2000);
    assert(first.exec_ranges[0].end == base1 + 0x2180);

    LatGuestPeInfoV2 second = inspect(fd, base2 + 0x2000, 0x200, 0x400);
    assert(second.guest_base == base2);
    assert(!memcmp(first.source_sha256, second.source_sha256, 32));
    LatGuestPeInfoV2 partial = inspect(fd, base1 + 0x2040, 0x60, 0x440);
    assert(partial.guest_base == base1);
    assert(partial.exec_ranges[0].begin == base1 + 0x2040);
    assert(partial.exec_ranges[0].end == base1 + 0x20a0);

    LatGuestPeInfoV2 image_info;
    struct stat image_stat;
    char image_error[256];
    assert(!lat_guest_pe_inspect_image_v2(fd, base1, 0x5000, &image_info,
                                          &image_stat, image_error,
                                          sizeof(image_error)));
    assert(!lat_guest_pe_identify_v2(fd, &image_stat, NULL, &image_info,
                                       image_error, sizeof(image_error)));
    assert(image_info.guest_base == base1 && image_info.exec_range_count == 2);
    assert(image_info.exec_ranges[0].begin == base1 + 0x2000);
    assert(image_info.exec_ranges[0].end == base1 + 0x2180);
    assert(image_info.exec_ranges[1].begin == base1 + 0x4000);
    assert(image_info.exec_ranges[1].end == base1 + 0x4200);

    LatFileDigest *checksum = lat_file_digest_new();
    uint8_t digest[32];
    gsize digest_size = sizeof(digest);
    lat_file_digest_update(checksum, data, FIXTURE_SIZE);
    lat_file_digest_get(checksum, digest, &digest_size);
    lat_file_digest_free(checksum);
    assert(!memcmp(first.source_sha256, digest, sizeof(digest)));

    LatGuestPeTrackerV2 *tracker = lat_guest_pe_tracker_new_v2();
    lat_guest_pe_tracker_note_v2(tracker, &first);
    lat_guest_pe_tracker_note_v2(tracker, &second);
    lat_guest_pe_tracker_note_v2(tracker, &first);
    LatGuestPeSourceV2 source1, source2;
    assert(lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x2020, &source1));
    assert(lat_guest_pe_tracker_lookup_v2(tracker, base2 + 0x2020, &source2));
    assert(source1.rva == 0x2020 && source2.rva == source1.rva);
    assert(source1.guest_base == base1 && source2.guest_base == base2);
    assert(!memcmp(source1.sha256, source2.sha256, 32));
    static const uint32_t denied[] = {0, 0x1fff, 0x2180, 0x21ff, 0x3000,
                                      0x4000, 0x4280, 0x9000};
    for (size_t i = 0; i < G_N_ELEMENTS(denied); i++) {
        assert(!lat_guest_pe_tracker_lookup_v2(tracker, base1 + denied[i], NULL));
    }
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, 0x1000, NULL));
    assert(!lat_guest_pe_tracker_lookup_v2(NULL, base1 + 0x2020, NULL));

    /* Removing the middle preserves both surviving file-backed fragments. */
    assert(lat_guest_pe_tracker_remove_range_v2(tracker, base1 + 0x2080, 0x40) == 1);
    assert(lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x207f, &source1));
    assert(source1.guest_end == base1 + 0x2080);
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x2080, NULL));
    assert(lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x20c0, &source1));
    assert(source1.guest_begin == base1 + 0x20c0 && source1.rva == 0x20c0);
    assert(lat_guest_pe_tracker_remove_range_v2(tracker, base1 + 0x1fff, 0x21) == 1);
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x201f, NULL));
    assert(lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x2020, NULL));
    assert(lat_guest_pe_tracker_remove_range_v2(tracker, base1 + 0x2160, 0x40) == 1);
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x2160, NULL));
    assert(lat_guest_pe_tracker_remove_range_v2(tracker, base1, 0x5000) == 2);
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, base1 + 0x2020, NULL));
    assert(lat_guest_pe_tracker_lookup_v2(tracker, base2 + 0x2020, NULL));
    assert(!lat_guest_pe_tracker_remove_range_v2(tracker, UINT64_MAX, 1));
    assert(!lat_guest_pe_tracker_remove_range_v2(tracker, base2, 0));

    /* A replacement mapping at one base cannot retain the old identity. */
    second.source_sha256[0] ^= 1;
    lat_guest_pe_tracker_note_v2(tracker, &second);
    assert(lat_guest_pe_tracker_lookup_v2(tracker, base2 + 0x2020, &source2));
    assert(!memcmp(source2.sha256, second.source_sha256, 32));
    assert(lat_guest_pe_tracker_remove_range_v2(tracker, base2, 0x5000) == 1);
    lat_guest_pe_tracker_free_v2(tracker);

    /* Non-executable .text and file padding are not PE code. */
    rejects(fd, base1 + 0x3000, 0x200, 0x600);
    rejects(fd, base1 + 0x2180, 0x80, 0x580);
    LatGuestPeInfoV2 zero_fill = inspect(fd, base1 + 0x4000, 0x280, 0x800);
    assert(zero_fill.exec_ranges[0].end == base1 + 0x4200);
    rejects(fd, base1 + 0x4200, 0x80, 0xa00);

    /* A raw-file mapping whose sections have distinct RVA deltas is not an image. */
    rejects(fd, base1, FIXTURE_SIZE, 0);
    rejects(fd, base1 + 0x2000, 0x600, 0x400);
    rejects(fd, base1, 0x400, 0);
    rejects(-1, base1, 0x1000, 0);
    rejects(fd, UINT64_MAX - 0x100, 0x200, 0x400);
    rejects(fd, base1, 0x200, UINT64_MAX - 0x100);
    rejects(fd, 0, 0x200, 0x400);
    rejects(fd, base1, 0, 0x400);

    data[FIXTURE_SIZE - 1] ^= 1;
    store(fd, data, FIXTURE_SIZE);
    LatGuestPeInfoV2 changed = inspect(fd, base1 + 0x2000, 0x200, 0x400);
    assert(memcmp(first.source_sha256, changed.source_sha256, 32));
}

static void malformed_headers(int fd, uint8_t data[FIXTURE_SIZE])
{
    static const struct {
        size_t offset;
        uint32_t value;
        size_t width;
    } corrupt[] = {
        {0, 0, 2}, {0x3c, UINT32_MAX, 4}, {0x3c, 0x20, 4},
        {NT_OFFSET, 0, 4}, {NT_OFFSET + 4, 0x14c, 2},
        {NT_OFFSET + 6, 0, 2}, {NT_OFFSET + 6, 97, 2},
        {NT_OFFSET + 20, 111, 2}, {NT_OFFSET + 20, 0xffff, 2},
        {NT_OFFSET + 22, 0, 2}, {OPTIONAL_OFFSET, 0x10b, 2},
        {OPTIONAL_OFFSET + 16, 0x5000, 4},
        {OPTIONAL_OFFSET + 56, 0, 4},
        {OPTIONAL_OFFSET + 56, 0x4100, 4},
        {OPTIONAL_OFFSET + 60, SECTION_OFFSET + 119, 4},
        {OPTIONAL_OFFSET + 60, FIXTURE_SIZE + 1, 4},
        {OPTIONAL_OFFSET + 108, 17, 4},
        {OPTIONAL_OFFSET + 112 + 5 * 8, 0x5001, 4},
        {OPTIONAL_OFFSET + 112 + 5 * 8 + 4, UINT32_MAX, 4},
        {SECTION_OFFSET + 8, UINT32_MAX, 4},
        {SECTION_OFFSET + 12, 0x100, 4},
        {SECTION_OFFSET + 12, UINT32_MAX, 4},
        {SECTION_OFFSET + 16, FIXTURE_SIZE, 4},
        {SECTION_OFFSET + 20, 0x100, 4},
        {SECTION_OFFSET + 20, UINT32_MAX, 4},
        {SECTION_OFFSET + 40 + 12, 0x2100, 4},
        {SECTION_OFFSET + 40 + 20, 0x500, 4},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(corrupt); i++) {
        build_pe_fixture(data);
        if (corrupt[i].width == 2) {
            write16(data + corrupt[i].offset, corrupt[i].value);
        } else {
            write32(data + corrupt[i].offset, corrupt[i].value);
        }
        store(fd, data, FIXTURE_SIZE);
        rejects(fd, 0x140002000, 0x200, 0x400);
    }
    build_pe_fixture(data);
    write64(data + OPTIONAL_OFFSET + 24, UINT64_MAX - 0x10);
    store(fd, data, FIXTURE_SIZE);
    rejects(fd, 0x140002000, 0x200, 0x400);

    static const size_t truncated[] = {0, 63, NT_OFFSET + 23,
                                       OPTIONAL_OFFSET + 111,
                                       SECTION_OFFSET + 119, 0x9ff};
    for (size_t i = 0; i < G_N_ELEMENTS(truncated); i++) {
        build_pe_fixture(data);
        store(fd, data, truncated[i]);
        rejects(fd, 0x140002000, 0x200, 0x400);
    }
}

static void flat_image(int fd, uint8_t data[FIXTURE_SIZE])
{
    build_pe_fixture(data);
    write32(data + SECTION_OFFSET + 12, 0x400);
    write32(data + SECTION_OFFSET + 40 + 12, 0x600);
    write32(data + SECTION_OFFSET + 80 + 12, 0x800);
    write32(data + OPTIONAL_OFFSET + 16, 0x420);
    store(fd, data, FIXTURE_SIZE);
    LatGuestPeInfoV2 info = inspect(fd, 0x140000000, FIXTURE_SIZE, 0);
    assert(info.guest_base == 0x140000000 && info.exec_range_count == 2);
    assert(info.exec_ranges[0].begin == info.guest_base + 0x400);
    assert(info.exec_ranges[0].end == info.guest_base + 0x580);
    assert(info.exec_ranges[1].begin == info.guest_base + 0x800);
    assert(info.exec_ranges[1].end == info.guest_base + 0xa00);
    LatGuestPeTrackerV2 *tracker = lat_guest_pe_tracker_new_v2();
    lat_guest_pe_tracker_note_v2(tracker, &info);
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, info.guest_base, NULL));
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, info.guest_base + 0x600, NULL));
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, info.guest_base + 0xa00, NULL));
    assert(lat_guest_pe_tracker_lookup_v2(tracker, info.guest_base + 0x420, NULL));
    lat_guest_pe_tracker_free_v2(tracker);

    build_pe_fixture(data);
    write32(data + SECTION_OFFSET + 8, 0);
    store(fd, data, FIXTURE_SIZE);
    info = inspect(fd, 0x140002000, 0x200, 0x400);
    assert(info.exec_ranges[0].end == info.guest_base + 0x2200);
}

static void file_identity(int fd, uint8_t data[FIXTURE_SIZE])
{
    const uint64_t base = UINT64_C(0x140000000);
    static const uint8_t empty[32];
    LatGuestPeInfoV2 info;
    struct stat first, current;
    char error[256];

    build_pe_fixture(data);
    store(fd, data, FIXTURE_SIZE);
    assert(!lat_guest_pe_inspect_image_v2(fd, base, 0x5000, &info, &first,
                                         error, sizeof(error)));
    assert(!memcmp(info.source_sha256, empty, sizeof(empty)));
    assert(!lat_guest_pe_identify_v2(fd, &first, NULL, &info,
                                    error, sizeof(error)));
    uint8_t digest[32];
    memcpy(digest, info.source_sha256, sizeof(digest));
    assert(memcmp(digest, empty, sizeof(empty)));
    assert(!lat_guest_pe_identify_v2(fd, &first, digest, &info,
                                    error, sizeof(error)));
    assert(!memcmp(digest, info.source_sha256, sizeof(digest)));

    int replacement = temporary_fd();
    store(replacement, data, FIXTURE_SIZE);
    assert(!fstat(replacement, &current));
    assert(!lat_guest_pe_same_file_v2(&first, &current));
    assert(lat_guest_pe_identify_v2(replacement, &first, digest, &info,
                                   error, sizeof(error)) == -1);
    assert(!close(replacement));

    data[0x420] ^= 1;
    store(fd, data, FIXTURE_SIZE);
    struct timespec stamps[2] = { { .tv_nsec = UTIME_OMIT }, first.st_mtim };
    stamps[1].tv_sec -= 10;
    assert(!futimens(fd, stamps));
    assert(lat_guest_pe_identify_v2(fd, &first, digest, &info,
                                  error, sizeof(error)) == -1);
    assert(!memcmp(digest, info.source_sha256, sizeof(digest)));
    assert(!lat_guest_pe_inspect_image_v2(fd, base, 0x5000, &info, &current,
                                         error, sizeof(error)));
    assert(!lat_guest_pe_same_file_v2(&first, &current));
    assert(!lat_guest_pe_identify_v2(fd, &current, NULL, &info,
                                    error, sizeof(error)));
    assert(memcmp(digest, info.source_sha256, sizeof(digest)));
}

static void tracker_overlapping_replacements(void)
{
    LatGuestPeTrackerV2 *tracker = lat_guest_pe_tracker_new_v2();
    LatGuestPeInfoV2 info = {
        .guest_base = 0x1000,
        .image_size = 0x100,
        .exec_range_count = 3,
        .exec_ranges = { {0x1060, 0x1070}, {0x1020, 0x1030}, {0x1040, 0x1050} },
        .source_sha256 = {1},
    };
    lat_guest_pe_tracker_note_v2(tracker, &info);
    assert(lat_guest_pe_tracker_remove_range_v2(tracker, 0x1028, 0x40) == 3);
    for (uint64_t pc = 0x1028; pc < 0x1068; pc++) {
        assert(!lat_guest_pe_tracker_lookup_v2(tracker, pc, NULL));
    }
    info.exec_range_count = 1;
    info.exec_ranges[0] = (LatGuestPeRangeV2){0x1024, 0x106c};
    info.guest_base = 0xff0;
    info.source_sha256[0] = 2;
    lat_guest_pe_tracker_note_v2(tracker, &info);
    for (uint64_t pc = 0x1020; pc < 0x1070; pc++) {
        LatGuestPeSourceV2 found;
        bool replacement = pc >= 0x1024 && pc < 0x106c;
        assert(lat_guest_pe_tracker_lookup_v2(tracker, pc, &found));
        assert(found.sha256[0] == (replacement ? 2 : 1));
        assert(found.rva == pc - (replacement ? 0xff0u : 0x1000u));
    }
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, 0x101f, NULL));
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, 0x1070, NULL));
    assert(lat_guest_pe_tracker_remove_range_v2(tracker, 0x1020, 0x50) == 3);
    assert(!lat_guest_pe_tracker_lookup_v2(tracker, 0x1020, NULL));
    lat_guest_pe_tracker_free_v2(tracker);
}

int main(void)
{
    highlow_relocations();
    uint8_t data[FIXTURE_SIZE];
    int fd = temporary_fd();
    build_pe_fixture(data);
    store(fd, data, sizeof(data));
    image_parser(fd, data);
    image_parser_pe32(fd);
    store(fd, data, sizeof(data));
    mapped_sources(fd, data);
    malformed_headers(fd, data);
    flat_image(fd, data);
    file_identity(fd, data);
    tracker_overlapping_replacements();
    assert(!close(fd));
    puts("test-aot-v2-guest-pe-map: PASS bases=2 exact-ranges invalidation malformed file-identity");
    return 0;
}
