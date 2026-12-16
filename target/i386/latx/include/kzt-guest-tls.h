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

/* struct rseq starts with cpu_id_start followed by cpu_id. */
#define KZT_GUEST_RSEQ_CPU_ID_OFFSET (2 * sizeof(uint32_t))
#define KZT_GUEST_RSEQ_CPU_ID_REGISTRATION_FAILED UINT32_C(0xfffffffe)

/*
 * Mark the current thread's Guest rseq area as unregistered.  KZT cannot
 * forward the Guest rseq syscall (the Host pthread's single rseq slot already
 * belongs to Host glibc, and the Host kernel rejects the x86 RSEQ_SIG), so
 * Guest glibc runs with rseq disabled.  New threads must inherit that state:
 * otherwise pthread_create() sees cpu_id == 0, retries registration and turns
 * the unsupported syscall into a fatal "rseq registration failed" abort.
 *
 * Returns 0 when cpu_id was written, -1 when the supplied layout cannot hold
 * a valid rseq area.
 */
static inline int kzt_guest_tls_rseq_mark_unregistered(
    uintptr_t static_start, uintptr_t thread_pointer, size_t static_size,
    intptr_t rseq_offset)
{
    uintptr_t distance;
    uintptr_t rseq_area;
    uintptr_t cpu_id_addr;

    if (!static_start || !thread_pointer || !static_size ||
        rseq_offset >= 0 ||
        static_size > UINTPTR_MAX - static_start ||
        thread_pointer < static_start ||
        thread_pointer - static_start > static_size) {
        return -1;
    }
    distance = (uintptr_t)0 - (uintptr_t)rseq_offset;
    if (distance < KZT_GUEST_RSEQ_CPU_ID_OFFSET ||
        distance > static_size ||
        distance > thread_pointer - static_start) {
        return -1;
    }
    rseq_area = thread_pointer - distance;
    cpu_id_addr = rseq_area + sizeof(uint32_t);
    if (cpu_id_addr > thread_pointer ||
        cpu_id_addr % __alignof__(uint32_t) != 0) {
        return -1;
    }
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

#endif
