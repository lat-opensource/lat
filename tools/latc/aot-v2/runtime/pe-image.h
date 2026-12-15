#ifndef LAT_AOT_V2_PE_IMAGE_H
#define LAT_AOT_V2_PE_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LAT_PE_MAX_SECTIONS 96
#define LAT_PE_SECTION_EXECUTE UINT32_C(0x20000000)
#define LAT_PE_SECTION_READ UINT32_C(0x40000000)
#define LAT_PE_SECTION_WRITE UINT32_C(0x80000000)
#define LAT_PE_RUNTIME_JUMP_SIZE 16u

enum {
    LAT_PE_MACHINE_I386 = 0x014c,
    LAT_PE_MACHINE_AMD64 = 0x8664,
};

typedef struct LatPeSectionV2 {
    uint32_t rva;
    uint32_t virtual_size;
    uint32_t raw_offset;
    uint32_t raw_size;
    uint32_t characteristics;
} LatPeSectionV2;

typedef struct LatPeImageV2 {
    uint64_t preferred_base;
    uint32_t nt_offset;
    uint32_t entry_rva;
    uint32_t image_size;
    uint32_t header_size;
    uint32_t relocation_rva;
    uint32_t relocation_size;
    uint16_t machine;
    uint16_t section_count;
    LatPeSectionV2 sections[LAT_PE_MAX_SECTIONS];
} LatPeImageV2;

typedef struct LatPeHighlowCursorV2 {
    const uint8_t *bytes;
    size_t size;
    size_t offset;
    size_t block_end;
    uint32_t page_rva;
    uint32_t image_size;
    uint32_t previous_end;
} LatPeHighlowCursorV2;

static inline uint32_t lat_pe_section_exec_size_v2(const LatPeSectionV2 *section)
{
    if (!(section->characteristics & LAT_PE_SECTION_EXECUTE)) return 0;
    return section->raw_size < section->virtual_size ?
           section->raw_size : section->virtual_size;
}

bool lat_pe_image_has_magic_fd_v2(int fd);
int lat_pe_image_parse_v2(const void *data, size_t size, LatPeImageV2 *image,
                         char *error, size_t error_size);
int lat_pe_image_read_fd_v2(int fd, LatPeImageV2 *image,
                            char *error, size_t error_size);
/* Only callers that handle both code modes may use the x86 variants. */
int lat_pe_image_parse_x86_v2(const void *data, size_t size,
                             LatPeImageV2 *image, char *error,
                             size_t error_size);
int lat_pe_image_read_x86_fd_v2(int fd, LatPeImageV2 *image,
                               char *error, size_t error_size);
/* Only initialized, file-backed executable bytes are valid translation input. */
bool lat_pe_image_exec_offset_v2(const LatPeImageV2 *image, uint64_t rva,
                                 uint64_t *offset, size_t *available);
bool lat_pe_image_data_offset_v2(const LatPeImageV2 *image, uint64_t rva,
                                 size_t size, uint64_t *offset);
/* First-stage PE32 support accepts only ordered, non-overlapping HIGHLOW
 * fixups and ABSOLUTE padding. The caller supplies the raw directory bytes.
 */
bool lat_pe_highlow_begin_v2(LatPeHighlowCursorV2 *cursor,
                             const LatPeImageV2 *image,
                             const uint8_t *bytes, size_t size);
/* 1: next fixup; 0: end; -1: malformed or unsupported directory. */
int lat_pe_highlow_next_v2(LatPeHighlowCursorV2 *cursor, uint32_t *rva);
/* Decode the fixed Wine/Chrome movabs-jump hotpatch form. */
bool lat_pe_runtime_jump_v2(const uint8_t *bytes, size_t size,
                            uint64_t *target);

#endif
