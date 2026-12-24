/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef LATX_KZT_GUEST_TLS_H
#define LATX_KZT_GUEST_TLS_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef CONFIG_LATX_KZT
#include "kzt-runtime.h"
#else
static inline bool latx_kzt_guest_tls_enabled(void)
{
    return false;
}
#endif

typedef struct CPUX86State CPUX86State;

#define KZT_GUEST_TLS_REFRESH_BUSY 1

/*
 * Linux UAPI struct rseq starts with cpu_id_start followed by cpu_id, has
 * minimum size ORIG_RSEQ_SIZE (32 bytes), and requires 32-byte alignment.
 */
#define KZT_GUEST_RSEQ_CPU_ID_OFFSET sizeof(uint32_t)
#define KZT_GUEST_RSEQ_MIN_SIZE (4 * sizeof(uint64_t))
#define KZT_GUEST_RSEQ_ALIGN (4 * sizeof(uint64_t))
#define KZT_GUEST_RSEQ_CPU_ID_REGISTRATION_FAILED UINT32_C(0xfffffffe)

typedef struct kzt_guest_tls_rseq_layout {
    uintptr_t static_start;
    uintptr_t thread_pointer;
    size_t static_size;
    size_t tcbhead_size;
    size_t tid_offset;
    size_t robust_prev_offset;
    size_t robust_head_offset;
    size_t robust_head_size;
} kzt_guest_tls_rseq_layout_t;

static inline bool kzt_guest_tls_ranges_overlap(
    size_t first_start, size_t first_size,
    size_t second_start, size_t second_size)
{
    if (first_start > SIZE_MAX - first_size ||
        second_start > SIZE_MAX - second_size) {
        return true;
    }
    return first_start < second_start + second_size &&
           second_start < first_start + first_size;
}

/*
 * Mark the current thread's Guest rseq area as unregistered.  KZT cannot
 * forward the Guest rseq syscall (the Host pthread's single rseq slot already
 * belongs to Host glibc, and the Host kernel rejects the x86 RSEQ_SIG), so
 * Guest glibc runs with rseq disabled.  New threads must inherit that state:
 * otherwise pthread_create() sees cpu_id == 0, retries registration and turns
 * the unsupported syscall into a fatal "rseq registration failed" abort.
 *
 * Supports both negative offsets (extra TLS below TP, e.g. glibc 2.44+) and
 * positive offsets (struct pthread::rseq_area above TP, e.g. glibc 2.35-2.43)
 * while rejecting overlaps with known TCB fields, invalid bounds, overflow,
 * and unaligned addresses.
 *
 * Returns 0 when cpu_id was written, -1 when the supplied layout cannot hold
 * a valid rseq area.
 */
static inline int kzt_guest_tls_rseq_mark_unregistered(
    const kzt_guest_tls_rseq_layout_t *layout,
    intptr_t rseq_offset)
{
    uintptr_t tls_below;
    size_t tcb_size;
    uintptr_t rseq_area;
    uintptr_t cpu_id_addr;

    if (!layout || !layout->static_start || !layout->thread_pointer ||
        !layout->static_size || rseq_offset == 0 ||
        layout->static_size > UINTPTR_MAX - layout->static_start ||
        layout->thread_pointer < layout->static_start ||
        layout->thread_pointer - layout->static_start > layout->static_size) {
        return -1;
    }
    tls_below = layout->thread_pointer - layout->static_start;
    tcb_size = layout->static_size - (size_t)tls_below;

    if (rseq_offset < 0) {
        uintptr_t distance = (uintptr_t)0 - (uintptr_t)rseq_offset;

        if (distance < KZT_GUEST_RSEQ_MIN_SIZE || distance > tls_below) {
            return -1;
        }
        rseq_area = layout->thread_pointer - distance;
    } else {
        uintptr_t offset = (uintptr_t)rseq_offset;

        if (!layout->tcbhead_size || !layout->robust_head_size ||
            tcb_size < KZT_GUEST_RSEQ_MIN_SIZE ||
            offset < layout->tcbhead_size ||
            offset > tcb_size - KZT_GUEST_RSEQ_MIN_SIZE) {
            return -1;
        }
        if (kzt_guest_tls_ranges_overlap(
                (size_t)offset, KZT_GUEST_RSEQ_MIN_SIZE,
                layout->tid_offset, sizeof(uint32_t)) ||
            kzt_guest_tls_ranges_overlap(
                (size_t)offset, KZT_GUEST_RSEQ_MIN_SIZE,
                layout->robust_prev_offset, sizeof(uintptr_t)) ||
            kzt_guest_tls_ranges_overlap(
                (size_t)offset, KZT_GUEST_RSEQ_MIN_SIZE,
                layout->robust_head_offset, layout->robust_head_size)) {
            return -1;
        }
        rseq_area = layout->thread_pointer + offset;
    }

    if (rseq_area % KZT_GUEST_RSEQ_ALIGN != 0) {
        return -1;
    }
    cpu_id_addr = rseq_area + KZT_GUEST_RSEQ_CPU_ID_OFFSET;
    *(uint32_t *)(void *)cpu_id_addr =
        KZT_GUEST_RSEQ_CPU_ID_REGISTRATION_FAILED;
    return 0;
}

#ifdef CONFIG_LATX_KZT
int kzt_guest_tls_snapshot_parent(CPUX86State *parent,
                                  CPUX86State *child);
int kzt_guest_tls_clone_parent_snapshot(const CPUX86State *parent,
                                        CPUX86State *child);
/* BUSY is returned only before allocating or executing Guest TLS state. */
int kzt_guest_tls_initialize(CPUX86State *parent, CPUX86State *child);
int kzt_guest_tls_refresh(CPUX86State *env);
int kzt_guest_tls_refresh_if_needed(CPUX86State *env);
int kzt_guest_tls_refresh_local(CPUX86State *env);
int kzt_guest_tls_static_confirmation_pending(CPUX86State *env);
void kzt_guest_tls_loader_tracking_enable(void);
void kzt_guest_tls_loader_tracking_reset(void);
void kzt_guest_tls_loader_event_begin(void);
int kzt_guest_tls_loader_event_observe(void);
int kzt_guest_loader_operation_active(void);
void kzt_guest_tls_execution_enter(CPUX86State *env);
void kzt_guest_tls_execution_leave(CPUX86State *env);
int kzt_guest_tls_execution_pause(CPUX86State *env);
void kzt_guest_tls_execution_resume(CPUX86State *env, int paused);
void kzt_guest_tls_fork_prepare(void);
void kzt_guest_tls_fork_prepare_early(void);
void kzt_guest_tls_fork_parent(void);
void kzt_guest_tls_fork_abort(void);
int kzt_guest_tls_syscall_pause(CPUX86State *env);
void kzt_guest_tls_after_fork_child(CPUX86State *env);
void kzt_guest_loader_after_fork_child(void);
uintptr_t kzt_guest_loader_hold_open(uintptr_t guest_name);
void kzt_guest_loader_hold_close(uintptr_t handle);
int kzt_guest_tls_preinitialize_static(CPUX86State *env,
                                       uintptr_t link_map_addr);
void kzt_guest_tls_destroy(CPUX86State *env);
int kzt_guest_tls_cleanup_robust_list(CPUX86State *env);
#else
static inline int kzt_guest_tls_snapshot_parent(CPUX86State *parent,
                                                CPUX86State *child)
{
    (void)parent;
    (void)child;
    return 0;
}

static inline int kzt_guest_tls_clone_parent_snapshot(
    const CPUX86State *parent, CPUX86State *child)
{
    (void)parent;
    (void)child;
    return 0;
}

static inline int kzt_guest_tls_initialize(CPUX86State *parent,
                                           CPUX86State *child)
{
    (void)parent;
    (void)child;
    return 0;
}

static inline void kzt_guest_tls_destroy(CPUX86State *env)
{
    (void)env;
}

static inline int kzt_guest_tls_cleanup_robust_list(CPUX86State *env)
{
    (void)env;
    return 0;
}

static inline int kzt_guest_tls_refresh(CPUX86State *env)
{
    (void)env;
    return 0;
}

static inline int kzt_guest_tls_refresh_if_needed(CPUX86State *env)
{
    (void)env;
    return 0;
}

static inline int kzt_guest_tls_refresh_local(CPUX86State *env)
{
    (void)env;
    return 0;
}

static inline int kzt_guest_tls_static_confirmation_pending(
    CPUX86State *env)
{
    (void)env;
    return 0;
}

static inline void kzt_guest_tls_loader_tracking_enable(void)
{
}

static inline void kzt_guest_tls_loader_tracking_reset(void)
{
}

static inline void kzt_guest_tls_loader_event_begin(void)
{
}

static inline int kzt_guest_tls_loader_event_observe(void)
{
    return 0;
}

static inline int kzt_guest_loader_operation_active(void)
{
    return 0;
}

static inline void kzt_guest_tls_execution_enter(CPUX86State *env)
{
    (void)env;
}

static inline void kzt_guest_tls_execution_leave(CPUX86State *env)
{
    (void)env;
}

static inline int kzt_guest_tls_execution_pause(CPUX86State *env)
{
    (void)env;
    return 0;
}

static inline void kzt_guest_tls_execution_resume(CPUX86State *env,
                                                  int paused)
{
    (void)env;
    (void)paused;
}

static inline void kzt_guest_tls_fork_prepare(void)
{
}

static inline void kzt_guest_tls_fork_prepare_early(void)
{
}

static inline void kzt_guest_tls_fork_abort(void) {}
static inline int kzt_guest_tls_syscall_pause(CPUX86State *env)
{
    (void)env;
    return 0;
}

static inline void kzt_guest_tls_fork_parent(void)
{
}

static inline void kzt_guest_tls_after_fork_child(CPUX86State *env)
{
    (void)env;
}

static inline void kzt_guest_loader_after_fork_child(void)
{
}

static inline uintptr_t kzt_guest_loader_hold_open(
    uintptr_t guest_name)
{
    (void)guest_name;
    return 0;
}

static inline void kzt_guest_loader_hold_close(uintptr_t handle)
{
    (void)handle;
}

static inline int kzt_guest_tls_preinitialize_static(
    CPUX86State *env, uintptr_t link_map_addr)
{
    (void)env;
    (void)link_map_addr;
    return 0;
}

#endif

typedef enum kzt_guest_tls_callback_decision {
    KZT_GUEST_TLS_CALLBACK_CONTINUE = 0,
    KZT_GUEST_TLS_CALLBACK_RETRY_ONCE,
    KZT_GUEST_TLS_CALLBACK_FATAL,
} kzt_guest_tls_callback_decision_t;

/*
 * Decide how kzt_dynamic_library_change_callback() handles a local Guest TLS
 * refresh before dynamic-library constructors run.  A transient BUSY without
 * any deferred pre-RELRO static TLS confirmation remains non-fatal (for
 * example when RT_CONSISTENT precedes relocations on older glibc, or during
 * concurrent loader activity).  Once pre-RELRO preparation deferred static
 * TLS confirmation, constructors may proceed only after a local refresh
 * succeeds and clears the owning thread's pending flag.
 */
static inline kzt_guest_tls_callback_decision_t
kzt_guest_tls_callback_refresh_decision(
    int tls_result,
    int pending_before_refresh,
    int pending_after_refresh,
    int retried)
{
    if (tls_result == 0) {
        return pending_after_refresh
                   ? KZT_GUEST_TLS_CALLBACK_FATAL
                   : KZT_GUEST_TLS_CALLBACK_CONTINUE;
    }
    if (tls_result == KZT_GUEST_TLS_REFRESH_BUSY) {
        if (!pending_before_refresh && !pending_after_refresh) {
            return KZT_GUEST_TLS_CALLBACK_CONTINUE;
        }
        return retried
                   ? KZT_GUEST_TLS_CALLBACK_FATAL
                   : KZT_GUEST_TLS_CALLBACK_RETRY_ONCE;
    }
    return KZT_GUEST_TLS_CALLBACK_FATAL;
}

#endif
