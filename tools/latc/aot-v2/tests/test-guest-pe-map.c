#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "guest-pe-map.h"

#include <assert.h>
#include <fcntl.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FIXTURE_SIZE 0x1000
#define NT_OFFSET 0x80
#define OPTIONAL_OFFSET (NT_OFFSET + 24)
#define SECTION_OFFSET (OPTIONAL_OFFSET + 240)

static void write16(uint8_t *data, uint16_t value)
{
    value = GUINT16_TO_LE(value);
    memcpy(data, &value, sizeof(value));
}

static void write32(uint8_t *data, uint32_t value)
{
    value = GUINT32_TO_LE(value);
    memcpy(data, &value, sizeof(value));
}

static void write64(uint8_t *data, uint64_t value)
{
    value = GUINT64_TO_LE(value);
    memcpy(data, &value, sizeof(value));
}

static void section(uint8_t *data, const char name[8], uint32_t rva,
                     uint32_t virtual_size, uint32_t raw_offset,
                     uint32_t raw_size, uint32_t characteristics)
{
    memcpy(data, name, 8);
    write32(data + 8, virtual_size);
    write32(data + 12, rva);
    write32(data + 16, raw_size);
    write32(data + 20, raw_offset);
    write32(data + 36, characteristics);
}

static void fixture(uint8_t data[FIXTURE_SIZE])
{
    memset(data, 0, FIXTURE_SIZE);
    memcpy(data, "MZ", 2);
    write32(data + 0x3c, NT_OFFSET);
    memcpy(data + NT_OFFSET, "PE\0\0", 4);
    write16(data + NT_OFFSET + 4, 0x8664);
    write16(data + NT_OFFSET + 6, 3);
    write16(data + NT_OFFSET + 20, 240);
    write16(data + NT_OFFSET + 22, 2);
    uint8_t *optional = data + OPTIONAL_OFFSET;
    write16(optional, 0x20b);
    write32(optional + 16, 0x2020);
    write64(optional + 24, 0x140000000);
    write32(optional + 32, 0x1000);
    write32(optional + 36, 0x200);
    write32(optional + 56, 0x5000);
    write32(optional + 60, 0x400);
    write32(optional + 108, 16);
    section(data + SECTION_OFFSET, "renamed!", 0x2000, 0x180,
            0x400, 0x200, 0x60000020);
    section(data + SECTION_OFFSET + 40, ".text\0\0\0", 0x3000, 0x80,
            0x600, 0x200, 0x40000040);
    section(data + SECTION_OFFSET + 80, ".data\0\0\0", 0x4000, 0x280,
            0x800, 0x200, 0x60000020);
    memset(data + 0x400, 0x90, 0x200);
    memset(data + 0x800, 0xcc, 0x200);
}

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

static LatGuestPeInfoV2 inspect(int fd, uint64_t start, uint64_t size,
                                uint64_t offset)
{
    LatGuestPeInfoV2 info;
    char error[256];
    int result = lat_guest_pe_inspect_mapping_v2(fd, start, size, offset,
                                                 &info, error, sizeof(error));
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
    assert(lat_guest_pe_inspect_mapping_v2(fd, start, size, offset,
                                           &info, error, sizeof(error)) == -1);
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

    GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
    uint8_t digest[32];
    gsize digest_size = sizeof(digest);
    g_checksum_update(checksum, data, FIXTURE_SIZE);
    g_checksum_get_digest(checksum, digest, &digest_size);
    g_checksum_free(checksum);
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
        fixture(data);
        if (corrupt[i].width == 2) {
            write16(data + corrupt[i].offset, corrupt[i].value);
        } else {
            write32(data + corrupt[i].offset, corrupt[i].value);
        }
        store(fd, data, FIXTURE_SIZE);
        rejects(fd, 0x140002000, 0x200, 0x400);
    }
    fixture(data);
    write64(data + OPTIONAL_OFFSET + 24, UINT64_MAX - 0x10);
    store(fd, data, FIXTURE_SIZE);
    rejects(fd, 0x140002000, 0x200, 0x400);

    static const size_t truncated[] = {0, 63, NT_OFFSET + 23,
                                       OPTIONAL_OFFSET + 111,
                                       SECTION_OFFSET + 119, 0x9ff};
    for (size_t i = 0; i < G_N_ELEMENTS(truncated); i++) {
        fixture(data);
        store(fd, data, truncated[i]);
        rejects(fd, 0x140002000, 0x200, 0x400);
    }
}

static void flat_image(int fd, uint8_t data[FIXTURE_SIZE])
{
    fixture(data);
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

    fixture(data);
    write32(data + SECTION_OFFSET + 8, 0);
    store(fd, data, FIXTURE_SIZE);
    info = inspect(fd, 0x140002000, 0x200, 0x400);
    assert(info.exec_ranges[0].end == info.guest_base + 0x2200);
}

int main(void)
{
    uint8_t data[FIXTURE_SIZE];
    int fd = temporary_fd();
    fixture(data);
    store(fd, data, sizeof(data));
    mapped_sources(fd, data);
    malformed_headers(fd, data);
    flat_image(fd, data);
    assert(!close(fd));
    puts("test-aot-v2-guest-pe-map: PASS bases=2 exact-ranges invalidation malformed");
    return 0;
}
