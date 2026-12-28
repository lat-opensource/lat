#ifndef LATC_TBSET_H
#define LATC_TBSET_H

#include "lat-tb-key-set.h"
#include "latc-elf-source.h"

#include <stdbool.h>
#include <stddef.h>

int latc_tbset_source_flags(const char *source, uint32_t *flags,
                            char *error, size_t error_size);

int latc_tbset_apply(const char *path, const char *source_path,
                     const LatcExecRanges *ranges,
                     bool ignore_outside_exec,
                     uint8_t digest[32], char *error, size_t error_size);

#endif
