#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "latc-aot-v2-coverage.h"

typedef struct Shared {
    LatcCoverage coverage;
    _Atomic unsigned admitted;
} Shared;

typedef struct Writer {
    Shared *shared;
    LatcCoverageThread *slot;
} Writer;

static void *write_across_close(void *opaque)
{
    Writer *writer = opaque;
    Shared *shared = writer->shared;
    LatcCoverageThread *slot = writer->slot;

    assert(latc_coverage_is_open(&shared->coverage));
    latc_coverage_increment(&slot->c_hits);
    assert(latc_coverage_is_open(&shared->coverage));
    atomic_fetch_add(&shared->admitted, 1);
    while (latc_coverage_is_open(&shared->coverage)) {
        sched_yield();
    }
    /* Complete a dispatch already admitted before the cutoff. */
    latc_coverage_increment(&slot->fast_hits);
    for (unsigned i = 0; i < 10000; i++) {
        if (latc_coverage_is_open(&shared->coverage)) {
            latc_coverage_increment(&slot->fast_hits);
        }
    }
    return NULL;
}

static void wait_clean(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void)
{
    Shared *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(shared != MAP_FAILED);
    LatcCoverage *coverage = &shared->coverage;
    assert(!latc_coverage_is_open(coverage));
    latc_coverage_open(coverage);
    assert(latc_coverage_is_open(coverage));

    pid_t early = fork();
    assert(early >= 0);
    if (early == 0) {
        LatcCoverageThread *slot = latc_coverage_add_thread(coverage, 0,
                                                            getpid(), getpid());
        assert(slot && slot->image == 1);
        latc_coverage_increment(&slot->c_hits);
        _exit(0);
    }
    wait_clean(early);

    LatcCoverageThread *main_slot = latc_coverage_add_thread(coverage, 0,
                                                             getpid(), getpid());
    assert(main_slot && main_slot->image == 2);
    pthread_t threads[2];
    Writer writers[2];
    for (unsigned i = 0; i < 2; i++) {
        writers[i].shared = shared;
        writers[i].slot = latc_coverage_add_thread(coverage, main_slot->image,
                                                    getpid(), i + 1);
        assert(writers[i].slot);
        assert(!pthread_create(&threads[i], NULL, write_across_close, &writers[i]));
    }
    while (atomic_load(&shared->admitted) < 2) {
        sched_yield();
    }
    assert(latc_coverage_close(coverage));
    assert(!latc_coverage_close(coverage));
    assert(atomic_load(&coverage->threads[0].published) == 1);
    assert(atomic_load(&coverage->threads[0].c_hits) == 1);
    for (unsigned i = 0; i < 2; i++) {
        assert(!pthread_join(threads[i], NULL));
        assert(writers[i].slot->image == main_slot->image);
        assert(atomic_load(&writers[i].slot->c_hits) == 1);
        assert(atomic_load(&writers[i].slot->fast_hits) == 1);
    }
    atomic_store(&coverage->thread_count, LATC_COVERAGE_MAX_THREADS);
    assert(!latc_coverage_add_thread(coverage, 0, getpid(), getpid()));
    assert(atomic_load(&coverage->overflow) == 1);
    return munmap(shared, sizeof(*shared)) != 0;
}
