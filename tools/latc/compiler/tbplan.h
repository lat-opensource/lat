#ifndef LATC_TBPLAN_H
#define LATC_TBPLAN_H

#include "cfg_program.h"

#include <stdbool.h>
#include <stddef.h>

int latc_tbplan_write(const char *source, const char *input, const char *directory,
                       bool static_input, size_t batch_size, size_t work_budget,
                       const char *config_path,
                       char *error, size_t error_size);
/* Private compiler job. The owner stages canonical input before sending 'G'
 * on stdin, 'P' to allow a concurrent CFG writer, or a digit '2' to '4'
 * to also grant that many total workers to the writer and the closure.
 * EOF, invalid input or timeout never creates a plan. */
int latc_tbplan_write_offline(const char *source, const char *input,
                               const char *directory, const char *raw_output,
                               size_t batch_size, size_t work_budget,
                               const char *config_path, const uint8_t config_digest[32],
                               int timeout_ms, unsigned cfg_workers,
                               char *error, size_t error_size);
int latc_tbplan_write_source(const char *source, const char *input,
                            const char *directory, size_t batch_size,
                            size_t work_budget, const char *config_path,
                            const uint8_t config_digest[32], uint64_t sequence,
                            char *error, size_t error_size);
/* Prints safe relative shard names/modes only after validating the whole plan. */
int latc_tbplan_list(const char *source, const char *directory,
                      char *error, size_t error_size);
int latc_tbplan_list_offline(const char *source, const char *input,
                              const char *directory, const char *config_path,
                              char *error, size_t error_size);
int latc_tbplan_validate_module(const char *source, const char *directory,
                                 const char *module, char *error, size_t error_size);
int latc_tbplan_validate_module_fd(const char *source, const char *directory,
                                   int module_fd, char *error, size_t error_size);
int latc_tbplan_load_base_cfg(const char *source,
                              const char *directory, const char *config_path,
                              CfgProgram *program, uint8_t digest[32],
                              uint8_t tbset_digest[32],
                              char *error, size_t error_size);

#endif
