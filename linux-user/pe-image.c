#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pe-image.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    PE_EXECUTABLE_IMAGE = 0x0002,
    PE32 = 0x10b,
    PE32_PLUS = 0x20b,
    PE_SECTION_SIZE = 40,
    PE32_DIRECTORY_OFFSET = 96,
    PE32_PLUS_DIRECTORY_OFFSET = 112,
    PE_RELOCATION_DIRECTORY_INDEX = 5,
};

typedef bool (*PeRead)(const void *source, void *buffer, size_t size,
                       uint64_t offset);

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16;
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

static int invalid(char *error, size_t error_size, const char *message)
{
    if (error && error_size) {
        snprintf(error, error_size, "%s", message);
    }
    errno = ENOEXEC;
    return -1;
}

static bool overlaps(uint64_t a, uint64_t as, uint64_t b, uint64_t bs)
{
    return as && bs && a < b + bs && b < a + as;
}

static int parse_image(const void *source, uint64_t size, PeRead read,
                       bool allow_i386, LatPeImageV2 *image, char *error,
                       size_t error_size)
{
    uint8_t dos[64], nt[24], optional[PE32_PLUS_DIRECTORY_OFFSET];
    uint8_t relocation[8];
    if (!source || !image || size < sizeof(dos) ||
        !read(source, dos, sizeof(dos), 0) || memcmp(dos, "MZ", 2)) {
        return invalid(error, error_size, "missing PE DOS header");
    }
    LatPeImageV2 result = { .nt_offset = le32(dos + 0x3c) };
    uint64_t optional_offset = (uint64_t)result.nt_offset + sizeof(nt);
    if (result.nt_offset < sizeof(dos) || optional_offset > size ||
        !read(source, nt, sizeof(nt), result.nt_offset)) {
        return invalid(error, error_size, "truncated PE header");
    }
    result.machine = le16(nt + 4);
    bool i386 = result.machine == LAT_PE_MACHINE_I386;
    if (memcmp(nt, "PE\0\0", 4) ||
        (result.machine != LAT_PE_MACHINE_AMD64 && !(allow_i386 && i386)) ||
        !(le16(nt + 22) & PE_EXECUTABLE_IMAGE)) {
        return invalid(error, error_size, "unsupported PE machine or image");
    }
    uint16_t directory_offset = i386 ? PE32_DIRECTORY_OFFSET :
                                      PE32_PLUS_DIRECTORY_OFFSET;
    result.section_count = le16(nt + 6);
    uint16_t optional_size = le16(nt + 20);
    uint64_t table_offset = optional_offset + optional_size;
    uint64_t table_end = table_offset + result.section_count * PE_SECTION_SIZE;
    if (!result.section_count || result.section_count > LAT_PE_MAX_SECTIONS ||
        optional_size < directory_offset || table_end > size) {
        return invalid(error, error_size, i386 ? "invalid PE32 header bounds" :
                                                "invalid PE32+ header bounds");
    }
    if (!read(source, optional, directory_offset, optional_offset) ||
        le16(optional) != (i386 ? PE32 : PE32_PLUS)) {
        return invalid(error, error_size, i386 ? "invalid PE32 optional header" :
                                                "invalid PE32+ optional header");
    }
    uint32_t directory_count = le32(optional + directory_offset - 4);
    if (directory_count > (uint32_t)(optional_size - directory_offset) / 8) {
        return invalid(error, error_size, "invalid PE data directory count");
    }
    result.entry_rva = le32(optional + 16);
    result.preferred_base = i386 ? le32(optional + 28) : le64(optional + 24);
    result.image_size = le32(optional + 56);
    result.header_size = le32(optional + 60);
    if (directory_count > PE_RELOCATION_DIRECTORY_INDEX) {
        if (!read(source, relocation, sizeof(relocation),
                  optional_offset + directory_offset +
                  PE_RELOCATION_DIRECTORY_INDEX * 8)) {
            return invalid(error, error_size,
                           "truncated PE relocation directory");
        }
        result.relocation_rva = le32(relocation);
        result.relocation_size = le32(relocation + 4);
    }
    if (table_end > result.header_size || result.header_size > size ||
        result.header_size > result.image_size ||
        result.entry_rva >= result.image_size ||
        result.preferred_base > UINT64_MAX - result.image_size ||
        (i386 && result.preferred_base + result.image_size > (UINT64_C(1) << 32)) ||
        (result.relocation_size &&
         (result.relocation_rva >= result.image_size ||
          (uint64_t)result.relocation_rva + result.relocation_size >
              result.image_size))) {
        return invalid(error, error_size, "invalid PE image bounds");
    }
    uint8_t table[LAT_PE_MAX_SECTIONS * PE_SECTION_SIZE];
    if (!read(source, table, table_end - table_offset, table_offset)) {
        return invalid(error, error_size, "truncated PE section table");
    }
    for (uint16_t i = 0; i < result.section_count; i++) {
        const uint8_t *entry = table + i * PE_SECTION_SIZE;
        LatPeSectionV2 *section = &result.sections[i];
        *section = (LatPeSectionV2) {
            .rva = le32(entry + 12), .virtual_size = le32(entry + 8),
            .raw_offset = le32(entry + 20), .raw_size = le32(entry + 16),
            .characteristics = le32(entry + 36),
        };
        if (!section->virtual_size) section->virtual_size = section->raw_size;
        if ((section->virtual_size &&
             (section->rva < result.header_size ||
              (uint64_t)section->rva + section->virtual_size > result.image_size)) ||
            (section->raw_size &&
             (section->raw_offset < result.header_size ||
              (uint64_t)section->raw_offset + section->raw_size > size))) {
            return invalid(error, error_size, "invalid PE section bounds");
        }
        for (uint16_t j = 0; j < i; j++) {
            const LatPeSectionV2 *previous = &result.sections[j];
            if (overlaps(section->rva, section->virtual_size,
                         previous->rva, previous->virtual_size) ||
                overlaps(section->raw_offset, section->raw_size,
                         previous->raw_offset, previous->raw_size)) {
                return invalid(error, error_size, "overlapping PE sections");
            }
        }
    }
    *image = result;
    return 0;
}

static bool read_memory(const void *source, void *buffer, size_t size,
                        uint64_t offset)
{
    memcpy(buffer, (const uint8_t *)source + offset, size);
    return true;
}

static bool read_fd(const void *source, void *buffer, size_t size,
                    uint64_t offset)
{
    int fd = *(const int *)source;
    uint8_t *bytes = buffer;
    while (size) {
        ssize_t count = pread(fd, bytes, size, (off_t)offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        bytes += count;
        size -= count;
        offset += count;
    }
    return true;
}

bool lat_pe_image_has_magic_fd_v2(int fd)
{
    uint8_t magic[2];
    return read_fd(&fd, magic, sizeof(magic), 0) && !memcmp(magic, "MZ", 2);
}

int lat_pe_image_parse_v2(const void *data, size_t size, LatPeImageV2 *image,
                         char *error, size_t error_size)
{
    return parse_image(data, size, read_memory, false, image, error, error_size);
}

int lat_pe_image_parse_x86_v2(const void *data, size_t size,
                             LatPeImageV2 *image, char *error,
                             size_t error_size)
{
    return parse_image(data, size, read_memory, true, image, error, error_size);
}

static int read_pe_image_fd(int fd, bool allow_i386, LatPeImageV2 *image,
                            char *error, size_t error_size)
{
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_size < 0) {
        return invalid(error, error_size, "cannot read PE image");
    }
    return parse_image(&fd, status.st_size, read_fd, allow_i386, image, error,
                       error_size);
}

int lat_pe_image_read_fd_v2(int fd, LatPeImageV2 *image,
                            char *error, size_t error_size)
{
    return read_pe_image_fd(fd, false, image, error, error_size);
}

int lat_pe_image_read_x86_fd_v2(int fd, LatPeImageV2 *image,
                               char *error, size_t error_size)
{
    return read_pe_image_fd(fd, true, image, error, error_size);
}

bool lat_pe_image_exec_offset_v2(const LatPeImageV2 *image, uint64_t rva,
                                 uint64_t *offset, size_t *available)
{
    if (!image) return false;
    for (uint16_t i = 0; i < image->section_count; i++) {
        const LatPeSectionV2 *section = &image->sections[i];
        uint32_t size = lat_pe_section_exec_size_v2(section);
        if (rva >= section->rva && rva - section->rva < size) {
            uint64_t delta = rva - section->rva;
            if (offset) *offset = section->raw_offset + delta;
            if (available) *available = size - delta;
            return true;
        }
    }
    return false;
}

bool lat_pe_image_data_offset_v2(const LatPeImageV2 *image, uint64_t rva,
                                 size_t size, uint64_t *offset)
{
    if (!image || !size || rva < image->header_size) {
        if (image && size && rva <= image->header_size &&
            size <= image->header_size - rva) {
            if (offset) *offset = rva;
            return true;
        }
        return false;
    }
    for (uint16_t i = 0; i < image->section_count; i++) {
        const LatPeSectionV2 *section = &image->sections[i];
        uint32_t span = section->virtual_size < section->raw_size ?
            section->virtual_size : section->raw_size;
        if (rva < section->rva || rva - section->rva > span ||
            size > span - (rva - section->rva)) {
            continue;
        }
        if (offset) *offset = section->raw_offset + (rva - section->rva);
        return true;
    }
    return false;
}

bool lat_pe_highlow_begin_v2(LatPeHighlowCursorV2 *cursor,
                             const LatPeImageV2 *image,
                             const uint8_t *bytes, size_t size)
{
    if (!cursor || !image || image->machine != LAT_PE_MACHINE_I386 ||
        !bytes || size < 8 || size != image->relocation_size) {
        return false;
    }
    *cursor = (LatPeHighlowCursorV2) {
        .bytes = bytes,
        .size = size,
        .image_size = image->image_size,
    };
    return true;
}

int lat_pe_highlow_next_v2(LatPeHighlowCursorV2 *cursor, uint32_t *rva)
{
    while (cursor->offset < cursor->size) {
        if (cursor->offset == cursor->block_end) {
            if (cursor->size - cursor->offset < 8) {
                return -1;
            }
            const uint8_t *block = cursor->bytes + cursor->offset;
            uint32_t page = le32(block);
            uint32_t size = le32(block + 4);
            if ((page & 0xfff) || size < 8 || (size & 3) ||
                size > cursor->size - cursor->offset) {
                return -1;
            }
            cursor->page_rva = page;
            cursor->block_end = cursor->offset + size;
            cursor->offset += 8;
            continue;
        }
        uint16_t entry = le16(cursor->bytes + cursor->offset);
        unsigned int type = entry >> 12;
        cursor->offset += 2;
        if (!type) {
            continue;
        }
        uint64_t target = (uint64_t)cursor->page_rva + (entry & 0xfff);
        uint64_t end = target + sizeof(uint32_t);
        if (type != 3 || target < cursor->previous_end ||
            end > cursor->image_size) {
            return -1;
        }
        cursor->previous_end = end;
        *rva = target;
        return 1;
    }
    return 0;
}

bool lat_pe_runtime_jump_v2(const uint8_t *bytes, size_t size,
                            uint64_t *target)
{
    if (!bytes || size < LAT_PE_RUNTIME_JUMP_SIZE ||
        bytes[0] != 0x48 || bytes[1] != 0xb8 ||
        bytes[10] != 0xff || bytes[11] != 0xe0 ||
        bytes[12] || bytes[13] || bytes[14] || bytes[15]) {
        return false;
    }
    if (target) *target = le64(bytes + 2);
    return true;
}
