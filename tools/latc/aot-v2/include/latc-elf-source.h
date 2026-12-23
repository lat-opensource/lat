#ifndef LATC_ELF_SOURCE_H
#define LATC_ELF_SOURCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct LatcExecRange {
    uint64_t start;
    uint64_t size;
} LatcExecRange;

typedef struct LatcExecRanges {
    LatcExecRange *items;
    size_t count;
} LatcExecRanges;

void latc_exec_ranges_destroy(LatcExecRanges *ranges);
bool latc_exec_ranges_contains(const LatcExecRanges *ranges, uint64_t address);

int latc_source_load_ranges_fd(int fd, LatcExecRanges *ranges,
                               char *error, size_t error_size);
int latc_source_preferred_base_fd(int fd, uint64_t *base,
                                  char *error, size_t error_size);
int latc_source_preferred_base_data(const void *data, size_t size,
                                    uint64_t *base,
                                    char *error, size_t error_size);
int latc_source_load_ranges(const char *path, LatcExecRanges *ranges,
                            char *error, size_t error_size);

#endif
