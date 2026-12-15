#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "guest-pe-map.h"
#include "pe-image.h"

#include <errno.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(LAT_GUEST_PE_MAX_EXEC_RANGES >= LAT_PE_MAX_SECTIONS,
               "PE mapping can include every executable section");

struct LatGuestPeTrackerV2 {
    /* Disjoint, sorted by guest address. */
    GArray *ranges;
};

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

bool lat_guest_pe_same_file_v2(const struct stat *left, const struct stat *right)
{
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino &&
           left->st_size == right->st_size &&
           left->st_mtim.tv_sec == right->st_mtim.tv_sec &&
           left->st_mtim.tv_nsec == right->st_mtim.tv_nsec &&
           left->st_ctim.tv_sec == right->st_ctim.tv_sec &&
           left->st_ctim.tv_nsec == right->st_ctim.tv_nsec;
}

static bool digest_file(int fd, uint64_t size, uint8_t digest[32])
{
    LatFileDigest *checksum = lat_file_digest_new();
    uint8_t buffer[64 * 1024];
    for (uint64_t offset = 0; offset < size;) {
        size_t count = MIN(sizeof(buffer), size - offset);
        if (!read_at(fd, buffer, count, offset)) {
            lat_file_digest_free(checksum);
            return false;
        }
        lat_file_digest_update(checksum, buffer, count);
        offset += count;
    }
    gsize digest_size = 32;
    lat_file_digest_get(checksum, digest, &digest_size);
    lat_file_digest_free(checksum);
    return digest_size == 32;
}

int lat_guest_pe_identify_v2(int fd, const struct stat *file_stat,
                             const uint8_t *cached_sha256, LatGuestPeInfoV2 *info,
                             char *error, size_t error_size)
{
    struct stat after;
    uint8_t digest[32];
    if (!info || !file_stat || !S_ISREG(file_stat->st_mode) ||
        file_stat->st_size < 0 ||
        (!cached_sha256 && !digest_file(fd, file_stat->st_size, digest)) ||
        fstat(fd, &after) || !lat_guest_pe_same_file_v2(file_stat, &after)) {
        return invalid(error, error_size, "cannot identify mapped PE image");
    }
    memcpy(info->source_sha256, cached_sha256 ? cached_sha256 : digest, sizeof(digest));
    return 0;
}

static int consider_image_range(uint64_t file_offset, uint64_t mapping_size,
                                uint64_t guest_start, uint64_t raw_offset,
                                uint64_t raw_size, uint64_t rva,
                                uint64_t image_size, bool *have_base,
                                uint64_t *guest_base,
                                char *error, size_t error_size)
{
    uint64_t file_end = file_offset + mapping_size;
    uint64_t raw_end = raw_offset + raw_size;
    uint64_t begin = MAX(file_offset, raw_offset);
    uint64_t end = MIN(file_end, raw_end);
    if (begin >= end) {
        return 0;
    }

    uint64_t guest_begin = guest_start + (begin - file_offset);
    uint64_t range_rva = rva + (begin - raw_offset);
    if (guest_begin < range_rva) {
        return invalid(error, error_size, "mapped PE base underflows");
    }
    uint64_t base = guest_begin - range_rva;
    if (!base || base > UINT64_MAX - image_size ||
        (*have_base && base != *guest_base)) {
        return invalid(error, error_size, "inconsistent mapped PE base");
    }
    *have_base = true;
    *guest_base = base;
    return 1;
}

static bool pe32_mapped_base_valid(const LatPeImageV2 *image, uint64_t base)
{
    return base < (UINT64_C(1) << 32) &&
           image->image_size <= (UINT64_C(1) << 32) - base &&
           (base == image->preferred_base || image->relocation_size);
}

int lat_guest_pe_inspect_mapping_v2(int fd, uint64_t guest_start,
                                    uint64_t mapping_size, uint64_t file_offset,
                                    LatGuestPeInfoV2 *info, struct stat *file_stat,
                                    char *error, size_t error_size)
{
    if (!info || !file_stat || !mapping_size || guest_start > UINT64_MAX - mapping_size ||
        file_offset > UINT64_MAX - mapping_size) {
        return invalid(error, error_size, "invalid mapped PE range");
    }

    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) || status.st_size < 0) {
        return invalid(error, error_size, "mapping has no PE DOS header");
    }
    LatPeImageV2 image;
    if (lat_pe_image_read_x86_fd_v2(fd, &image, error, error_size)) {
        return -1;
    }
    LatGuestPeInfoV2 output = {
        .nt_offset = image.nt_offset,
        .entry_rva = image.entry_rva,
        .preferred_base = image.preferred_base,
        .image_size = image.image_size,
        .machine = image.machine,
    };

    bool have_base = false;
    int range = consider_image_range(file_offset, mapping_size, guest_start,
                                     0, image.header_size, 0, image.image_size,
                                     &have_base, &output.guest_base,
                                     error, error_size);
    if (range < 0) {
        return -1;
    }
    for (uint16_t i = 0; i < image.section_count; i++) {
        const LatPeSectionV2 *section = &image.sections[i];
        range = consider_image_range(file_offset, mapping_size, guest_start,
                                     section->raw_offset, section->raw_size,
                                     section->rva, image.image_size,
                                     &have_base, &output.guest_base,
                                     error, error_size);
        if (range < 0) {
            return -1;
        }
    }
    if (!have_base) {
        return invalid(error, error_size, "mapping is outside PE image data");
    }
    if (image.machine == LAT_PE_MACHINE_I386 &&
        !pe32_mapped_base_valid(&image, output.guest_base)) {
        return invalid(error, error_size, "invalid PE32 mapped base");
    }
    for (uint16_t i = 0; i < image.section_count; i++) {
        const LatPeSectionV2 *section = &image.sections[i];
        uint64_t code_size = lat_pe_section_exec_size_v2(section);
        if (!code_size) {
            continue;
        }
        uint64_t file_end = file_offset + mapping_size;
        uint64_t section_end = section->raw_offset + code_size;
        uint64_t begin = MAX(file_offset, section->raw_offset);
        uint64_t end = MIN(file_end, section_end);
        if (begin >= end) {
            continue;
        }
        uint64_t guest_begin = guest_start + (begin - file_offset);
        output.exec_ranges[output.exec_range_count++] = (LatGuestPeRangeV2) {
            .begin = guest_begin,
            .end = guest_begin + (end - begin),
        };
    }
    if (!output.exec_range_count) {
        return invalid(error, error_size, "mapping has no PE executable bytes");
    }
    *file_stat = status;
    *info = output;
    return 0;
}

int lat_guest_pe_inspect_image_v2(int fd, uint64_t guest_base,
                                  uint64_t mapping_size, LatGuestPeInfoV2 *info,
                                  struct stat *file_stat,
                                  char *error, size_t error_size)
{
    if (!info || !file_stat || !guest_base || !mapping_size ||
        guest_base > UINT64_MAX - mapping_size) {
        return invalid(error, error_size, "invalid mapped PE image range");
    }

    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) || status.st_size < 0) {
        return invalid(error, error_size, "mapping has no PE DOS header");
    }
    LatPeImageV2 image;
    if (lat_pe_image_read_x86_fd_v2(fd, &image, error, error_size)) {
        return -1;
    }
    if (mapping_size < image.image_size) {
        return invalid(error, error_size, "mapped PE image is truncated");
    }
    if (image.machine == LAT_PE_MACHINE_I386 &&
        !pe32_mapped_base_valid(&image, guest_base)) {
        return invalid(error, error_size, "invalid PE32 mapped base");
    }
    LatGuestPeInfoV2 output = {
        .nt_offset = image.nt_offset,
        .entry_rva = image.entry_rva,
        .preferred_base = image.preferred_base,
        .image_size = image.image_size,
        .guest_base = guest_base,
        .machine = image.machine,
    };
    for (uint16_t i = 0; i < image.section_count; i++) {
        const LatPeSectionV2 *section = &image.sections[i];
        uint64_t code_size = lat_pe_section_exec_size_v2(section);
        if (!code_size ||
            !(section->characteristics & LAT_PE_SECTION_EXECUTE)) {
            continue;
        }
        uint64_t begin = guest_base + section->rva;
        if (begin < guest_base || begin > UINT64_MAX - code_size) {
            return invalid(error, error_size,
                           "mapped PE executable range overflows");
        }
        output.exec_ranges[output.exec_range_count++] = (LatGuestPeRangeV2) {
            .begin = begin,
            .end = begin + code_size,
        };
    }
    if (!output.exec_range_count) {
        return invalid(error, error_size, "mapping has no PE executable bytes");
    }
    *file_stat = status;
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

static guint pe_range_after(const GArray *ranges, uint64_t address)
{
    guint lo = 0, hi = ranges->len;
    while (lo < hi) {
        guint mid = lo + (hi - lo) / 2;
        if (g_array_index(ranges, LatGuestPeSourceV2, mid).guest_end <= address) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

size_t lat_guest_pe_tracker_remove_range_v2(LatGuestPeTrackerV2 *tracker,
                                             uint64_t start, uint64_t size)
{
    if (!tracker || !size || start > UINT64_MAX - size) {
        return 0;
    }
    uint64_t end = start + size;
    GArray *ranges = tracker->ranges;
    guint first = pe_range_after(ranges, start);
    guint last = first;
    while (last < ranges->len &&
           g_array_index(ranges, LatGuestPeSourceV2, last).guest_begin < end) {
        last++;
    }
    size_t removed = last - first;
    if (!removed) {
        return 0;
    }

    LatGuestPeSourceV2 *left = &g_array_index(ranges, LatGuestPeSourceV2, first);
    LatGuestPeSourceV2 *right = &g_array_index(ranges, LatGuestPeSourceV2, last - 1);
    bool keep_left = left->guest_begin < start;
    bool keep_right = right->guest_end > end;
    if (keep_left && keep_right && left == right) {
        LatGuestPeSourceV2 suffix = *right;
        left->guest_end = start;
        suffix.guest_begin = end;
        g_array_insert_val(ranges, first + 1, suffix);
        return removed;
    }
    if (keep_left) {
        left->guest_end = start;
        first++;
    }
    if (keep_right) {
        right->guest_begin = end;
        last--;
    }
    if (first < last) {
        g_array_remove_range(ranges, first, last - first);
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
            .machine = info->machine,
        };
        memcpy(range.sha256, info->source_sha256, sizeof(range.sha256));
        lat_guest_pe_tracker_remove_range_v2(tracker, exec->begin,
                                             exec->end - exec->begin);
        guint index = pe_range_after(tracker->ranges, exec->begin);
        g_array_insert_val(tracker->ranges, index, range);
    }
}

bool lat_guest_pe_tracker_lookup_v2(const LatGuestPeTrackerV2 *tracker,
                                    uint64_t pc, LatGuestPeSourceV2 *source)
{
    if (!tracker) {
        return false;
    }
    guint index = pe_range_after(tracker->ranges, pc);
    if (index == tracker->ranges->len) {
        return false;
    }
    const LatGuestPeSourceV2 *range = &g_array_index(tracker->ranges,
                                                     LatGuestPeSourceV2, index);
    if (pc < range->guest_begin) {
        return false;
    }
    if (source) {
        *source = *range;
        source->rva = pc - range->guest_base;
    }
    return true;
}
