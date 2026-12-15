#ifndef LATC_AOT_V2_COVERAGE_H
#define LATC_AOT_V2_COVERAGE_H

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>

#define LATC_COVERAGE_MAGIC UINT64_C(0x4c4154434f563032)
#define LATC_COVERAGE_ENV "LATX_AOT_V2_COVERAGE_FILE"
#define LATC_COVERAGE_PREVIOUS_ENV "LATX_AOT_V2_COVERAGE_PREVIOUS"
#define LATC_COVERAGE_MAX_THREADS 4096
#define LATC_COVERAGE_MAX_EVENTS (1U << 22)
#define LATC_COVERAGE_MAP_FILE_COPY (UINT64_C(1) << 32)

enum {
    LATC_COVERAGE_OPEN = 1,
    LATC_COVERAGE_CLOSED = 2,
};

typedef enum LatcCoverageKind {
    LATC_COVERAGE_IMAGE = 1, /* previous, fork cursor, proc pid, ns inode, us */
    LATC_COVERAGE_MAP,      /* start, size, offset, dev, ino, prot */
    LATC_COVERAGE_PROTECT,  /* start, size, prot */
    LATC_COVERAGE_UNMAP,    /* start, size */
    LATC_COVERAGE_REMAP,    /* old, old size, new, new size, keep old, prot */
    LATC_COVERAGE_MISS,     /* pc, semantic flags, page flags, raw flags, C, fast */
    LATC_COVERAGE_WRITE,    /* start, size, deactivated modules */
    LATC_COVERAGE_FAST_MISS,/* pc, semantic flags, page flags, raw flags, count */
} LatcCoverageKind;

typedef struct LatcCoverageEvent {
    _Atomic uint64_t kind;
    uint64_t image;
    uint64_t data[6];
} LatcCoverageEvent;

typedef struct LatcCoverageThread {
    _Atomic uint64_t published;
    uint64_t image;
    uint64_t pid;
    uint64_t tid;
    _Atomic uint64_t c_hits;
    _Atomic uint64_t fast_hits;
    _Atomic uint64_t legacy_hits;
    uint64_t reserved;
} LatcCoverageThread;

typedef struct LatcCoverage {
    uint64_t magic;
    uint64_t size;
    _Atomic uint64_t window;
    _Atomic uint64_t thread_count;
    _Atomic uint64_t overflow;
    _Atomic uint64_t event_count;
    _Atomic uint64_t errors;
    uint64_t reserved;
    LatcCoverageThread threads[LATC_COVERAGE_MAX_THREADS];
    LatcCoverageEvent events[LATC_COVERAGE_MAX_EVENTS];
} LatcCoverage;

typedef struct LatcCoverageProbe {
    const _Atomic uint64_t *window;
    LatcCoverageThread *slot;
} LatcCoverageProbe;

_Static_assert(sizeof(LatcCoverageThread) == 64,
               "coverage thread slots must not share cache lines");
_Static_assert(sizeof(LatcCoverageEvent) == 64,
               "coverage events must not share cache lines");
_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0),
               "coverage requires process-shared lock-free atomics");

/* Initialize an exclusively owned, zero-filled shared object. */
static inline void latc_coverage_open(LatcCoverage *coverage)
{
    coverage->magic = LATC_COVERAGE_MAGIC;
    coverage->size = sizeof(*coverage);
    atomic_store_explicit(&coverage->window, LATC_COVERAGE_OPEN,
                          memory_order_release);
}

/* The controller closes once at page readiness, then reaps all writers
 * before collecting counters. A dispatch admitted before this transition
 * may finish recording after it; there is no per-process stop signal. */
static inline bool latc_coverage_close(LatcCoverage *coverage)
{
    uint64_t open = LATC_COVERAGE_OPEN;

    return atomic_compare_exchange_strong_explicit(
        &coverage->window, &open, LATC_COVERAGE_CLOSED,
        memory_order_acq_rel, memory_order_acquire);
}

static inline bool latc_coverage_is_open(const LatcCoverage *coverage)
{
    return atomic_load_explicit(&coverage->window, memory_order_acquire) ==
           LATC_COVERAGE_OPEN;
}

static inline LatcCoverageThread *latc_coverage_add_thread(
    LatcCoverage *coverage, uint64_t image, uint64_t pid, uint64_t tid)
{
    uint64_t index = atomic_fetch_add_explicit(&coverage->thread_count, 1,
                                               memory_order_relaxed);
    if (index >= LATC_COVERAGE_MAX_THREADS) {
        atomic_store_explicit(&coverage->overflow, 1, memory_order_relaxed);
        return NULL;
    }

    LatcCoverageThread *slot = &coverage->threads[index];
    /* The first thread's index also allocates a globally unique image ID.
     * Subsequent threads supply that ID, including after a failed exec. */
    slot->image = image ? image : index + 1;
    slot->pid = pid;
    slot->tid = tid;
    atomic_store_explicit(&slot->published, 1, memory_order_release);
    return slot;
}

static inline LatcCoverageEvent *latc_coverage_event(
    LatcCoverage *coverage, LatcCoverageKind kind, uint64_t image,
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    uint64_t index = atomic_fetch_add_explicit(&coverage->event_count, 1,
                                               memory_order_relaxed);
    if (index >= LATC_COVERAGE_MAX_EVENTS) {
        atomic_store_explicit(&coverage->overflow, 1, memory_order_relaxed);
        return NULL;
    }
    LatcCoverageEvent *event = &coverage->events[index];
    event->image = image;
    event->data[0] = a;
    event->data[1] = b;
    event->data[2] = c;
    event->data[3] = d;
    event->data[4] = e;
    event->data[5] = f;
    atomic_store_explicit(&event->kind, kind, memory_order_release);
    return event;
}

/* Each counter has one writer; generated code uses aligned load/add/store. */
static inline void latc_coverage_increment(_Atomic uint64_t *counter)
{
    uint64_t value = atomic_load_explicit(counter, memory_order_relaxed);
    atomic_store_explicit(counter, value + 1, memory_order_relaxed);
}

#endif
