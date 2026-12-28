#ifndef LAT_AOT_V2_TEST_PE_FIXTURE_H
#define LAT_AOT_V2_TEST_PE_FIXTURE_H

#include <glib.h>
#include <stdint.h>
#include <string.h>

#define FIXTURE_SIZE 0x1000
#define NT_OFFSET 0x80
#define OPTIONAL_OFFSET (NT_OFFSET + 24)
#define SECTION_OFFSET (OPTIONAL_OFFSET + 240)

static inline void write16(uint8_t *data, uint16_t value)
{
    value = GUINT16_TO_LE(value);
    memcpy(data, &value, sizeof(value));
}

static inline void write32(uint8_t *data, uint32_t value)
{
    value = GUINT32_TO_LE(value);
    memcpy(data, &value, sizeof(value));
}

static inline void write64(uint8_t *data, uint64_t value)
{
    value = GUINT64_TO_LE(value);
    memcpy(data, &value, sizeof(value));
}

static inline void section(uint8_t *data, const char name[8], uint32_t rva,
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

static inline void build_pe_fixture(uint8_t data[FIXTURE_SIZE])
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
    write32(optional + 112 + 5 * 8, 0x3000);
    write32(optional + 112 + 5 * 8 + 4, 12);
    section(data + SECTION_OFFSET, "renamed!", 0x2000, 0x180,
            0x400, 0x200, 0x60000020);
    section(data + SECTION_OFFSET + 40, ".text\0\0\0", 0x3000, 0x80,
            0x600, 0x200, 0x40000040);
    section(data + SECTION_OFFSET + 80, ".data\0\0\0", 0x4000, 0x280,
            0x800, 0x200, 0x60000020);
    memset(data + 0x400, 0x90, 0x200);
    write32(data + 0x600, 0x3000);
    write32(data + 0x604, 12);
    write16(data + 0x608, 0xa020);
    memset(data + 0x800, 0xcc, 0x200);
}

#endif
