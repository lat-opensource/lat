#ifndef LATC_AOT_V2_RUNNER_H
#define LATC_AOT_V2_RUNNER_H

#include "qemu/typedefs.h"
#include "exec/cpu-defs.h"

#include <stdatomic.h>
#include <stdint.h>

typedef struct LatcAotV2Target {
    const void *host_address;
    const void *context;
    const _Atomic uint64_t *generation_address;
    target_ulong guest_pc;
    uint64_t generation;
    uint32_t cflags;
    bool code64;
    const uint64_t *guest_slots_end;
    uint64_t guest_slot_count;
    bool reader_held;
} LatcAotV2Target;

typedef struct LatcAotV2SignalDiagnostic {
    uint8_t source_sha256[32];
    target_ulong guest_pc;
    uint64_t generation;
    target_ulong guest_begin;
    target_ulong guest_end;
    int32_t stack_pointer_delta;
} LatcAotV2SignalDiagnostic;

typedef enum LatcAotV2InvalidationReason {
    LATC_AOT_V2_INVALIDATE_UNMAP,
    LATC_AOT_V2_INVALIDATE_MAP_FIXED,
    LATC_AOT_V2_INVALIDATE_PROTECTION,
    LATC_AOT_V2_INVALIDATE_CODE_WRITE,
} LatcAotV2InvalidationReason;

typedef enum LatcAotV2DispatchState {
    LATC_AOT_V2_DISPATCH_UNDECIDED,
    LATC_AOT_V2_DISPATCH_EMPTY_ELF,
    LATC_AOT_V2_DISPATCH_NORMAL,
} LatcAotV2DispatchState;

extern _Atomic LatcAotV2DispatchState latc_aot_v2_dispatch_state;

/* Serialize AOT state across fork and retain registered modules in the child. */
void latc_aot_v2_consume_environment(void);
#define LATX_AOT_V2_PE_MANIFEST_ENV "LATX_AOT_V2_PE_MANIFEST"
const char *latc_aot_v2_auto_pe_manifest_env(const char *exec_path);
void latc_aot_v2_note_pe_manifest_open(const char *path);
bool latc_aot_v2_strict_enabled(void);
void latc_aot_v2_fork_start(void);
void latc_aot_v2_fork_end(CPUState *cpu, bool child);
bool latc_aot_v2_mapping_enabled(void);
/* The observation hooks do not consult or change the AOT mapping registry. */
void latc_aot_v2_observe_fork_locked(void);
void latc_aot_v2_observe_map(uint64_t start, uint64_t len, int prot,
                            int fd, uint64_t offset, bool file_copy);
void latc_aot_v2_observe_unmap(uint64_t start, uint64_t len);
void latc_aot_v2_observe_protect(uint64_t start, uint64_t len, int prot);
void latc_aot_v2_observe_remap(uint64_t old_start, uint64_t old_len,
                              uint64_t start, uint64_t len, bool keep_old,
                              int prot);
void latc_aot_v2_observe_miss(target_ulong pc, uint32_t cflags);
void *latc_aot_v2_observe_fast_miss(CPUArchState *env, target_ulong pc,
                                    uint32_t cflags);
/* Takes ownership of fd. ELF inspection is deferred while mmap is locked. */
void latc_aot_v2_note_mmap(int fd, uint64_t guest_start,
                           uint64_t mapping_size, uint64_t file_offset);
/* The caller holds mmap_lock and owns fd. This records attribution only. */
void latc_aot_v2_note_pe_mmap(int fd, uint64_t guest_start,
                              uint64_t mapping_size, uint64_t file_offset);
void latc_aot_v2_note_munmap(CPUState *cpu, uint64_t guest_start,
                             uint64_t mapping_size);
bool latc_aot_v2_invalidate_range(CPUState *cpu, uint64_t guest_start,
                                  uint64_t mapping_size,
                                  LatcAotV2InvalidationReason reason);
void latc_aot_v2_drain_mmaps(void);
bool latc_aot_v2_revalidate_range(uint64_t guest_start,
                                  uint64_t mapping_size);
bool latc_aot_v2_note_mremap(CPUState *cpu, uint64_t old_start,
                             uint64_t old_size, uint64_t new_start,
                             uint64_t new_size, bool keep_old);
void latc_aot_v2_report_stats(void);
void latc_aot_v2_report_coverage(bool before_exec);
/* Preserve pending JIT keys before exec replaces the current process image. */
void latc_aot_v2_flush_pending_keys(void);
void latc_aot_v2_flush_deferred_pending(void);
/* Close this process's lifecycle participant without touching compile state. */
void latc_aot_v2_session_detach(void);
/* Preserve internal lifecycle identity across a successful guest exec. */
char **latc_aot_v2_prepare_exec_env(char **envp);
void latc_aot_v2_release_exec_env(char **original, char **prepared);
/* Resume asynchronous collection after namespace setup allows host threads. */
void latc_aot_v2_start_deferred_submission(void);
/* Authenticate a host connection before guest namespaces hide its pathname. */
void latc_aot_v2_prepare_submission_channel(void);
/* Preserve internal source references before a guest closes/overwrites fd. */
int latc_aot_v2_relocate_source_fd(int fd);
/* Protect daemon-owned journal objects from guest pathname and fd admission. */
bool latc_aot_v2_record_journal_epoch(const char *epoch, bool packed);
bool latc_aot_v2_path_is_protected(const char *host_path);
bool latc_aot_v2_fd_is_protected(int host_fd);
/* Record a file-backed JIT translation request without execution counters. */
void latc_aot_v2_note_jit_key(target_ulong guest_pc, uint32_t cflags);
/* Opt-in journal integration. Check is memory-only under mmap_lock; a miss
 * unwinds the current runtime scope before any TB is allocated/published.
 * Service must run after cpu_exec_end / end_exclusive, never under mmap_lock.
 */
#define LATC_AOT_V2_KEY_RETRY 0x10006
void latc_aot_v2_key_scope_enter(CPUState *cpu, uint32_t cflags, bool atomic_step);
void latc_aot_v2_key_scope_leave(void);
void latc_aot_v2_key_gate(CPUState *cpu, target_ulong pc, uint32_t cflags);
/* Prepare the local key log before the tunnel takes mmap_lock. */
void latc_aot_v2_prepare_tunnel_key(target_ulong pc, uint32_t cflags);
void latc_aot_v2_key_publish_check(CPUState *cpu, target_ulong pc, uint32_t cflags);
bool latc_aot_v2_key_retry_pending(void);
bool latc_aot_v2_key_retry_service(CPUState *cpu);
bool latc_aot_v2_key_resume_jrra(target_ulong pc, uint32_t cflags);
/* Add TBs translated before a deferred ELF mapping was registered. */
void latc_aot_v2_collect_existing_jit_tbs(target_ulong guest_begin,
                                          target_ulong guest_end);
bool latc_aot_v2_is_file_pc(target_ulong guest_pc);
int latc_aot_v2_prepare(CPUArchState *env);
void latc_aot_v2_set_single_config(const uint8_t digest[32], GBytes *encoded);
bool latc_aot_v2_find_target(CPUState *cpu, target_ulong guest_pc,
                             uint32_t cflags, LatcAotV2Target *target);
bool latc_aot_v2_note_cached_miss(const LatcAotV2Target *target);
void latc_aot_v2_trace_generated_file_tb(target_ulong guest_pc,
                                         uint32_t cflags);
void latc_aot_v2_trace_jit_generated(target_ulong guest_pc, uint32_t cflags,
                                   uint32_t guest_size);
bool latc_aot_v2_activate_target(CPUState *cpu,
                                 const LatcAotV2Target *target);
void latc_aot_v2_release_target(CPUState *cpu, LatcAotV2Target *target,
                                bool normal_native_return);
void latc_aot_v2_drop_idle_reader(void);
void latc_aot_v2_release_current_execution(CPUState *cpu);
bool latc_aot_v2_contains_host_pc(uintptr_t host_pc);
bool latc_aot_v2_diagnose_host_pc(CPUState *cpu, uintptr_t host_pc,
                                  LatcAotV2SignalDiagnostic *diagnostic);
bool latc_aot_v2_restore_state(CPUState *cpu, uintptr_t host_pc);
bool latc_aot_v2_defer_signal_recovery(CPUState *cpu, uintptr_t host_pc,
                                       target_ulong *guest_pc);
void latc_aot_v2_drain_signal_recovery(CPUState *cpu);

void latx_debug_report_watch(uintptr_t host_pc);

#endif
