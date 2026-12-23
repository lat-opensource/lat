#ifndef LATC_AOT_RUNTIME_H
#define LATC_AOT_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

void latc_aot_runtime_init(void);
bool latc_aot_runtime_tracks_program(void);
bool latc_aot_runtime_program_pc(uint64_t guest_pc);
void latc_aot_runtime_note_tb_attempt(uint64_t guest_pc, uint32_t cflags);
void latc_aot_runtime_note_tb_generated(uint64_t guest_pc, uint32_t cflags,
                                        uint32_t guest_size);
void latc_aot_runtime_flush_stats(void);

#endif
