#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "guest-pe-map.h"

#include <errno.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PE_AMD64 0x8664
#define PE32_PLUS 0x20b
#define PE_EXECUTABLE_IMAGE 0x0002
#define PE_SECTION_EXECUTE 0x20000000
#define PE_SECTION_SIZE 40
#define PE_OPTIONAL_PREFIX_SIZE 112

typedef struct PeSection {
    uint32_t rva;
    uint32_t virtual_size;
    uint32_t raw_offset;
    uint32_t raw_size;
    uint32_t characteristics;
} PeSection;

struct LatGuestPeTrackerV2 {
    GArray *ranges;
};

static uint16_t read_le16(const uint8_t *data)
{
    uint16_t value;
    memcpy(&value, data, sizeof(value));
    return GUINT16_FROM_LE(value);
}

static uint32_t read_le32(const uint8_t *data)
{
    uint32_t value;
    memcpy(&value, data, sizeof(value));
    return GUINT32_FROM_LE(value);
}

static uint64_t read_le64(const uint8_t *data)
{
    uint64_t value;
    memcpy(&value, data, sizeof(value));
    return GUINT64_FROM_LE(value);
}

static int invalid(char *error, size_t error_size, const char *message)
{
    if (error && error_size) {
        snprintf(error, error_size, "%s", message);
    }
    errno = ENOEXEC;
    return -1;
}

static bool read_at(int fd, void *buffer, size_t size, uint64_t offset)
{
    uint8_t *bytes = buffer;
    while (size) {
        ssize_t count = pread(fd, bytes, size, (off_t)offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        bytes += count;
        size -= count;
        offset += count;
    }
    return true;
}

static bool digest_file(int fd, const struct stat *before, uint8_t digest[32])
{
    GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
    uint8_t buffer[64 * 1024];
    uint64_t size = before->st_size;
    for (uint64_t offset = 0; offset < size;) {
        size_t count = MIN(sizeof(buffer), size - offset);
        if (!read_at(fd, buffer, count, offset)) {
            g_checksum_free(checksum);
            return false;
        }
        g_checksum_update(checksum, buffer, count);
        offset += count;
    }
    gsize digest_size = 32;
    g_checksum_get_digest(checksum, digest, &digest_size);
    g_checksum_free(checksum);

    struct stat after;
    return digest_size == 32 && !fstat(fd, &after) &&
           before->st_dev == after.st_dev && before->st_ino == after.st_ino &&
           before->st_size == after.st_size &&
           before->st_mtim.tv_sec == after.st_mtim.tv_sec &&
           before->st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
           before->st_ctim.tv_sec == after.st_ctim.tv_sec &&
           before->st_ctim.tv_nsec == after.st_ctim.tv_nsec;
}

static bool overlaps(uint64_t start1, uint64_t size1,
                     uint64_t start2, uint64_t size2)
{
    return size1 && size2 && start1 < start2 + size2 && start2 < start1 + size1;
}

static bool read_sections(int fd, uint64_t table_offset, uint16_t count,
                          uint64_t file_size, uint32_t header_size,
                          uint32_t image_size, PeSection *sections)
{
    uint8_t table[LAT_GUEST_PE_MAX_EXEC_RANGES * PE_SECTION_SIZE];
    if (!read_at(fd, table, count * PE_SECTION_SIZE, table_offset)) {
        return false;
    }
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t *entry = table + i * PE_SECTION_SIZE;
        PeSection *section = &sections[i];
        *section = (PeSection) {
            .rva = read_le32(entry + 12),
            .virtual_size = read_le32(entry + 8),
            .raw_offset = read_le32(entry + 20),
            .raw_size = read_le32(entry + 16),
            .characteristics = read_le32(entry + 36),
        };
        if (!section->virtual_size) {
            section->virtual_size = section->raw_size;
        }
        if ((section->virtual_size &&
             (section->rva < header_size ||
              (uint64_t)section->rva + section->virtual_size > image_size)) ||
            (section->raw_size &&
             (section->raw_offset < header_size ||
              (uint64_t)section->raw_offset + section->raw_size > file_size))) {
            return false;
        }
        for (uint16_t j = 0; j < i; j++) {
            if (overlaps(section->rva, section->virtual_size,
                         sections[j].rva, sections[j].virtual_size) ||
                overlaps(section->raw_offset, section->raw_size,
                         sections[j].raw_offset, sections[j].raw_size)) {
                return false;
            }
        }
    }
    return true;
}

int lat_guest_pe_inspect_mapping_v2(int fd, uint64_t guest_start,
                                    uint64_t mapping_size, uint64_t file_offset,
                                    LatGuestPeInfoV2 *info,
                                    char *error, size_t error_size)
{
    if (!info || !mapping_size || guest_start > UINT64_MAX - mapping_size ||
        file_offset > UINT64_MAX - mapping_size) {
        return invalid(error, error_size, "invalid mapped PE range");
    }

    struct stat status;
    uint8_t dos[64], nt[24], optional[PE_OPTIONAL_PREFIX_SIZE];
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_size < (off_t)sizeof(dos) ||
        !read_at(fd, dos, sizeof(dos), 0) || memcmp(dos, "MZ", 2)) {
        return invalid(error, error_size, "mapping has no PE DOS header");
    }
    uint64_t file_size = status.st_size;
    LatGuestPeInfoV2 output = { .nt_offset = read_le32(dos + 0x3c) };
    uint64_t optional_offset = (uint64_t)output.nt_offset + sizeof(nt);
    if (output.nt_offset < sizeof(dos) || optional_offset > file_size ||
        !read_at(fd, nt, sizeof(nt), output.nt_offset) ||
        memcmp(nt, "PE\0\0", 4) || read_le16(nt + 4) != PE_AMD64 ||
        !(read_le16(nt + 22) & PE_EXECUTABLE_IMAGE)) {
        return invalid(error, error_size, "mapping is not an AMD64 PE image");
    }
    uint16_t section_count = read_le16(nt + 6);
    uint16_t optional_size = read_le16(nt + 20);
    uint64_t table_offset = optional_offset + optional_size;
    uint64_t table_end = table_offset + section_count * PE_SECTION_SIZE;
    if (!section_count || section_count > LAT_GUEST_PE_MAX_EXEC_RANGES ||
        optional_size < sizeof(optional) || table_end > file_size ||
        !read_at(fd, optional, sizeof(optional), optional_offset) ||
        read_le16(optional) != PE32_PLUS ||
        read_le32(optional + 108) > (optional_size - sizeof(optional)) / 8) {
        return invalid(error, error_size, "invalid PE32+ headers");
    }
    output.entry_rva = read_le32(optional + 16);
    output.preferred_base = read_le64(optional + 24);
    output.image_size = read_le32(optional + 56);
    uint32_t header_size = read_le32(optional + 60);
    PeSection sections[LAT_GUEST_PE_MAX_EXEC_RANGES];
    if (table_end > header_size || header_size > file_size ||
        header_size > output.image_size || output.entry_rva >= output.image_size ||
        output.preferred_base > UINT64_MAX - output.image_size ||
        !read_sections(fd, table_offset, section_count, file_size, header_size,
                       output.image_size, sections)) {
        return invalid(error, error_size, "invalid PE image or section bounds");
    }

    uint64_t file_end = file_offset + mapping_size;
    for (uint16_t i = 0; i < section_count; i++) {
        const PeSection *section = &sections[i];
        if (!(section->characteristics & PE_SECTION_EXECUTE)) {
            continue;
        }
        uint64_t code_size = MIN(section->raw_size, section->virtual_size);
        uint64_t begin = MAX(file_offset, section->raw_offset);
        uint64_t end = MIN(file_end, section->raw_offset + code_size);
        if (begin >= end) {
            continue;
        }

        /* Intersect in file coordinates before deriving the section's guest RVA. */
        uint64_t guest_begin = guest_start + (begin - file_offset);
        uint64_t rva = section->rva + (begin - section->raw_offset);
        if (guest_begin < rva) {
            return invalid(error, error_size, "mapped PE base underflows");
        }
        uint64_t base = guest_begin - rva;
        if (base > UINT64_MAX - output.image_size ||
            (!file_offset && base != guest_start) ||
            (output.exec_range_count && base != output.guest_base)) {
            return invalid(error, error_size, "inconsistent mapped PE base");
        }
        output.guest_base = base;
        output.exec_ranges[output.exec_range_count++] = (LatGuestPeRangeV2) {
            .begin = guest_begin,
            .end = guest_begin + (end - begin),
        };
    }
    if (!output.exec_range_count) {
        return invalid(error, error_size, "mapping has no PE executable bytes");
    }
    if (!digest_file(fd, &status, output.source_sha256)) {
        return invalid(error, error_size, "cannot identify mapped PE image");
    }
    *info = output;
    return 0;
}

LatGuestPeTrackerV2 *lat_guest_pe_tracker_new_v2(void)
{
    LatGuestPeTrackerV2 *tracker = g_new(LatGuestPeTrackerV2, 1);
    tracker->ranges = g_array_new(FALSE, FALSE, sizeof(LatGuestPeSourceV2));
    return tracker;
}

void lat_guest_pe_tracker_free_v2(LatGuestPeTrackerV2 *tracker)
{
    if (tracker) {
        g_array_free(tracker->ranges, TRUE);
        g_free(tracker);
    }
}

size_t lat_guest_pe_tracker_remove_range_v2(LatGuestPeTrackerV2 *tracker,
                                             uint64_t start, uint64_t size)
{
    if (!tracker || !size || start > UINT64_MAX - size) {
        return 0;
    }
    uint64_t end = start + size;
    size_t removed = 0;
    for (guint i = tracker->ranges->len; i > 0; i--) {
        LatGuestPeSourceV2 *range = &g_array_index(tracker->ranges,
                                                   LatGuestPeSourceV2, i - 1);
        if (start >= range->guest_end || end <= range->guest_begin) {
            continue;
        }
        removed++;
        if (start <= range->guest_begin && end >= range->guest_end) {
            g_array_remove_index_fast(tracker->ranges, i - 1);
        } else if (start <= range->guest_begin) {
            range->guest_begin = end;
        } else if (end >= range->guest_end) {
            range->guest_end = start;
        } else {
            LatGuestPeSourceV2 suffix = *range;
            range->guest_end = start;
            suffix.guest_begin = end;
            g_array_append_val(tracker->ranges, suffix);
        }
    }
    return removed;
}

void lat_guest_pe_tracker_note_v2(LatGuestPeTrackerV2 *tracker,
                                  const LatGuestPeInfoV2 *info)
{
    if (!tracker || !info ||
        info->exec_range_count > LAT_GUEST_PE_MAX_EXEC_RANGES ||
        info->guest_base > UINT64_MAX - info->image_size) {
        return;
    }
    for (uint16_t i = 0; i < info->exec_range_count; i++) {
        const LatGuestPeRangeV2 *exec = &info->exec_ranges[i];
        if (exec->begin < info->guest_base || exec->end <= exec->begin ||
            exec->end > info->guest_base + info->image_size) {
            continue;
        }
        LatGuestPeSourceV2 range = {
            .guest_base = info->guest_base,
            .guest_begin = exec->begin,
            .guest_end = exec->end,
        };
        memcpy(range.sha256, info->source_sha256, sizeof(range.sha256));
        lat_guest_pe_tracker_remove_range_v2(tracker, exec->begin,
                                             exec->end - exec->begin);
        g_array_append_val(tracker->ranges, range);
    }
}

bool lat_guest_pe_tracker_lookup_v2(const LatGuestPeTrackerV2 *tracker,
                                    uint64_t pc, LatGuestPeSourceV2 *source)
{
    if (!tracker) {
        return false;
    }
    for (guint i = 0; i < tracker->ranges->len; i++) {
        const LatGuestPeSourceV2 *range = &g_array_index(tracker->ranges,
                                                         LatGuestPeSourceV2, i);
        if (pc >= range->guest_begin && pc < range->guest_end) {
            if (source) {
                *source = *range;
                source->rva = pc - range->guest_base;
            }
            return true;
        }
    }
    return false;
}
