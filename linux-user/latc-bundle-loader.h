#ifndef LATC_BUNDLE_LOADER_H
#define LATC_BUNDLE_LOADER_H

#include <stdint.h>
#include <stdbool.h>

/* Return 1 for a bundle, 0 for a normal runner invocation, or -1 on error. */
int latc_bundle_inject_argv(int *argc, char ***argv);

/* Handle private Stage1 commands; return -1 to continue as a runner. */
int latc_bundle_sealed_dispatch(int *argc, char **argv);
int latc_bundle_sealed_guest_fd(const char *label);
const char *latc_bundle_sealed_guest_label(int fd);
int latc_bundle_open_sealed_guest(void);
void latc_bundle_note_export_start(void);
void latc_bundle_translation_batch(unsigned workers);
void latc_bundle_translation_enter(void);
void latc_bundle_translation_leave(void);
int latc_bundle_native_output_fd(uint64_t size);

/* Return the identity of the guest already verified by bundle injection. */
int latc_bundle_verified_guest(uint8_t digest[32], uint64_t *guest_begin,
                               uint64_t *guest_end);
int latc_bundle_verified_guest_digest(uint8_t digest[32]);
bool latc_bundle_native_export_eligible(void);
/* Borrowed fd for the original source of a PE native-export bundle. */
int latc_bundle_pe_source_fd(void);
/* Match an in-image disp32 in the sealed PE32 compiler input. */
bool latc_bundle_pe32_highlow_field(uint64_t field_pc, uint32_t value,
                                   uint32_t *field_rva);
/* Validated CFG upper bound for standalone compiler allocation. */
uint64_t latc_bundle_tb_count(void);

struct CPUState;
void latc_bundle_pretranslate(struct CPUState *cpu, uint64_t guest_entry);

/* Called at runtime translator entry and after a TB is installed. */
void latc_bundle_note_tb_attempt(uint64_t guest_pc, uint32_t cflags);
void latc_bundle_note_tb_generated(uint64_t guest_pc, uint32_t cflags,
                                  uint32_t guest_size);
void latc_bundle_flush_stats(void);

#endif
