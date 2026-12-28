#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "latc-elf-source.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int source_error(char *error, size_t size, const char *message)
{
    if (error && size) {
        snprintf(error, size, "%s", message);
    }
    return -1;
}

void latc_exec_ranges_destroy(LatcExecRanges *ranges)
{
    if (!ranges) {
        return;
    }
    free(ranges->items);
    ranges->items = NULL;
    ranges->count = 0;
}

bool latc_exec_ranges_contains(const LatcExecRanges *ranges, uint64_t address)
{
    if (!ranges) {
        return false;
    }
    for (size_t i = 0; i < ranges->count; i++) {
        const LatcExecRange *range = &ranges->items[i];
        if (address >= range->start &&
            address - range->start < range->size) {
            return true;
        }
    }
    return false;
}

int latc_source_load_ranges_fd(int fd, LatcExecRanges *ranges,
                               char *error, size_t error_size)
{
    if (fd < 0 || !ranges) {
        return source_error(error, error_size, "missing source range input");
    }
    memset(ranges, 0, sizeof(*ranges));
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        return source_error(error, error_size, "invalid ELF source size");
    }
    uint64_t size = (uint64_t)status.st_size;
    Elf64_Ehdr header;
    if (pread(fd, &header, sizeof(header), 0) != sizeof(header)) {
        return source_error(error, error_size, "cannot read ELF header");
    }
    if (memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_machine != EM_X86_64) {
        return source_error(error, error_size,
                            "expected little-endian ELF64 x86-64 executable");
    }
    if (header.e_shentsize != sizeof(Elf64_Shdr) || !header.e_shnum ||
        header.e_shstrndx >= header.e_shnum ||
        header.e_shoff > size ||
        header.e_shnum > (size - header.e_shoff) / sizeof(Elf64_Shdr)) {
        return source_error(error, error_size, "invalid ELF section table");
    }
    Elf64_Shdr *sections = malloc(header.e_shnum * sizeof(*sections));
    if (!sections) {
        return source_error(error, error_size,
                            "out of memory reading sections");
    }
    size_t bytes = header.e_shnum * sizeof(*sections);
    if (pread(fd, sections, bytes, (off_t)header.e_shoff) !=
        (ssize_t)bytes) {
        free(sections);
        return source_error(error, error_size, "cannot read ELF section table");
    }
    const Elf64_Shdr *shstr = &sections[header.e_shstrndx];
    if (shstr->sh_offset > size || shstr->sh_size > size - shstr->sh_offset) {
        free(sections);
        return source_error(error, error_size,
                            "ELF section string table outside file");
    }
    size_t count = 0;
    for (uint16_t i = 0; i < header.e_shnum; i++) {
        const Elf64_Shdr *section = &sections[i];
        if ((section->sh_flags & SHF_EXECINSTR) && section->sh_size &&
            section->sh_type != SHT_NOBITS) {
            if (section->sh_addr > UINT64_MAX - section->sh_size) {
                free(sections);
                return source_error(error, error_size,
                                    "ELF executable range overflows");
            }
            count++;
        }
    }
    if (count) {
        ranges->items = calloc(count, sizeof(*ranges->items));
        if (!ranges->items) {
            free(sections);
            return source_error(error, error_size,
                                "out of memory reading executable ranges");
        }
    }
    size_t index = 0;
    for (uint16_t i = 0; i < header.e_shnum; i++) {
        const Elf64_Shdr *section = &sections[i];
        if ((section->sh_flags & SHF_EXECINSTR) && section->sh_size &&
            section->sh_type != SHT_NOBITS) {
            ranges->items[index++] = (LatcExecRange) {
                .start = section->sh_addr,
                .size = section->sh_size,
            };
        }
    }
    ranges->count = index;
    free(sections);
    return 0;
}

int latc_source_load_ranges(const char *path, LatcExecRanges *ranges,
                            char *error, size_t error_size)
{
    if (!path || !ranges) {
        return source_error(error, error_size, "missing source range input");
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (error && error_size) {
            snprintf(error, error_size, "%s: cannot open ELF source", path);
        }
        return -1;
    }
    char detail[256];
    int result = latc_source_load_ranges_fd(fd, ranges, detail, sizeof(detail));
    close(fd);
    if (result && error && error_size) {
        snprintf(error, error_size, "%s: %s", path, detail);
    }
    return result;
}

static int preferred_base_from_header(const Elf64_Ehdr *header,
                                      int (*next_program)(void *context,
                                                          size_t index,
                                                          Elf64_Phdr *out),
                                      void *context, uint64_t *base,
                                      char *error, size_t error_size)
{
    uint64_t result = UINT64_MAX;
    for (uint16_t i = 0; i < header->e_phnum; i++) {
        Elf64_Phdr phdr;
        if (next_program(context, i, &phdr)) {
            return source_error(error, error_size,
                                "cannot read ELF program headers");
        }
        if (phdr.p_type == PT_LOAD && phdr.p_memsz &&
            phdr.p_vaddr < result) {
            result = phdr.p_vaddr;
        }
    }
    if (result == UINT64_MAX) {
        return source_error(error, error_size,
                            "ELF source has no loadable segment");
    }
    *base = result;
    return 0;
}

typedef struct FdProgramContext {
    int fd;
    uint64_t offset;
} FdProgramContext;

static int next_fd_program(void *context, size_t index, Elf64_Phdr *out)
{
    FdProgramContext *fd = context;
    off_t offset = (off_t)(fd->offset + index * sizeof(*out));
    return pread(fd->fd, out, sizeof(*out), offset) != sizeof(*out);
}

int latc_source_preferred_base_fd(int fd, uint64_t *base,
                                  char *error, size_t error_size)
{
    if (fd < 0 || !base) {
        return source_error(error, error_size, "missing ELF source input");
    }
    struct stat status;
    if (fstat(fd, &status) || status.st_size < 0 ||
        (uint64_t)status.st_size < sizeof(Elf64_Ehdr)) {
        return source_error(error, error_size, "invalid ELF source size");
    }
    uint64_t size = (uint64_t)status.st_size;
    Elf64_Ehdr header;
    if (pread(fd, &header, sizeof(header), 0) != sizeof(header)) {
        return source_error(error, error_size, "cannot read ELF header");
    }
    if (memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
        header.e_phoff > size ||
        header.e_phnum > (size - header.e_phoff) / sizeof(Elf64_Phdr)) {
        return source_error(error, error_size, "invalid ELF program header table");
    }
    FdProgramContext context = { .fd = fd, .offset = header.e_phoff };
    return preferred_base_from_header(&header, next_fd_program,
                                      &context, base, error, error_size);
}

typedef struct MemoryProgramContext {
    const uint8_t *data;
    uint64_t offset;
} MemoryProgramContext;

static int next_memory_program(void *context, size_t index, Elf64_Phdr *out)
{
    MemoryProgramContext *memory = context;
    memcpy(out, memory->data + memory->offset + index * sizeof(*out),
           sizeof(*out));
    return 0;
}

int latc_source_preferred_base_data(const void *data, size_t size,
                                    uint64_t *base,
                                    char *error, size_t error_size)
{
    if (!data || !base || size < sizeof(Elf64_Ehdr)) {
        return source_error(error, error_size, "invalid ELF source size");
    }
    uint64_t file_size = (uint64_t)size;
    Elf64_Ehdr header;
    memcpy(&header, data, sizeof(header));
    if (memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
        header.e_phoff > file_size ||
        header.e_phnum > (file_size - header.e_phoff) / sizeof(Elf64_Phdr)) {
        return source_error(error, error_size, "invalid ELF program header table");
    }
    MemoryProgramContext context = {
        .data = data,
        .offset = header.e_phoff,
    };
    return preferred_base_from_header(&header, next_memory_program,
                                      &context, base, error, error_size);
}
