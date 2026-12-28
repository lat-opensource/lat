#ifndef LATC_AOT_PROVIDER_H
#define LATC_AOT_PROVIDER_H

#include <stdbool.h>
#include <stdint.h>

#define LATC_AOT_PROVIDER_VERSION 1u

struct CPUState;

/* Return -1 when not a provider invocation, 0 when prepared, or an exit status. */
int latc_aot_provider_dispatch(int *argc, char ***argv);
bool latc_aot_provider_active(void);
bool latc_aot_provider_source_is_fd(int fd);
bool latc_aot_provider_program_address(uint64_t guest_pc);

/* Export hooks used by the exact-key provider. */
bool latc_aot_export_eligible(void);
int latc_aot_export_verified_guest_digest(uint8_t digest[32]);
uint64_t latc_aot_export_tb_count(void);
void latc_aot_export_pretranslate(struct CPUState *cpu, uint64_t guest_entry);

#endif
