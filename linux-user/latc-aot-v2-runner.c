#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/rcu.h"

#include "qemu.h"
#include "exec/exec-all.h"
#include "exec/tb-context.h"
#include "exec/tb-hash.h"
#ifdef CONFIG_LATX_FAST_JMPCACHE
#include "exec/fasttb.h"
#endif
#include "latc-aot-v2-coverage.h"
#include "latc-aot-v2-runner.h"
#include "latc-aot-runtime.h"
#include "latc-build-id.h"
#include "latcd-client.h"
#include "latcd-protocol.h"
#include "journal-store.h"
#include "auto-config.h"
#include "lat-tb-key-set.h"
#include "lat-file-digest.h"
#include "lat-translation-config.h"
#include "latx-config.h"
#include "latx-options.h"
#include "guest-elf-map.h"
#include "module-loader.h"
#include "module-inspect.h"
#include "qemu-def.h"
#include "translate.h"

#include <dlfcn.h>
#include <elf.h>
#include <glib.h>
#include <math.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>

/* Loongnix 20 predates the public LoongArch HWCAP names. */
#ifndef HWCAP_LOONGARCH_LSX
#define HWCAP_LOONGARCH_LSX (1UL << 4)
#endif
#ifndef HWCAP_LOONGARCH_LASX
#define HWCAP_LOONGARCH_LASX (1UL << 5)
#endif
#ifndef HWCAP_LOONGARCH_LBT_X86
#define HWCAP_LOONGARCH_LBT_X86 (1UL << 10)
#endif

typedef struct LatAotV2RuntimeModule {
    LatAotLoadedModuleV2 loaded;
    char *path;
    bool legacy_fast_cache;
    struct LatAotV2RuntimeModule *next;
} LatAotV2RuntimeModule;

static uint8_t effective_config_digest[32];
static bool effective_config_ready;
static GBytes *effective_config;

void latc_aot_v2_set_config(const uint8_t digest[32], GBytes *encoded)
{
    if (!digest || !encoded) {
        effective_config_ready = false;
        return;
    }
    latx_translation_config_seal_startup();
    memcpy(effective_config_digest, digest, sizeof(effective_config_digest));
    g_clear_pointer(&effective_config, g_bytes_unref);
    effective_config = g_bytes_ref(encoded);
    effective_config_ready = true;
}

static int sealed_config_fd(const char *name, GBytes *bytes,
                            char *error, size_t error_size)
{
    if (!bytes) {
        snprintf(error, error_size, "effective configuration unavailable");
        errno = EINVAL;
        return -1;
    }
    gsize count;
    const char *data = g_bytes_get_data(bytes, &count);
    int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    size_t done = 0;
    if (fd >= 0) {
        while (done < count) {
            ssize_t n = write(fd, data + done, count - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            done += n;
        }
        if (done == count && !fcntl(fd, F_ADD_SEALS,
            F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)) return fd;
        int saved = errno;
        close(fd);
        errno = saved;
    }
    snprintf(error, error_size, "cannot seal translation configuration: %s", strerror(errno));
    return -1;
}

typedef enum LatAotV2ModuleState {
    LAT_AOT_V2_MODULE_MISSING,
    LAT_AOT_V2_MODULE_REJECTED,
    LAT_AOT_V2_MODULE_REGISTERED,
    LAT_AOT_V2_MODULE_INACTIVE,
} LatAotV2ModuleState;

typedef struct LatAotV2ModuleStats {
    uint8_t source_sha256[32];
    _Atomic uint64_t guest_begin;
    _Atomic uint64_t guest_end;
    _Atomic uint64_t source_base;
    _Atomic LatAotV2ModuleState state;
    _Atomic uint64_t aot_lookups;
    _Atomic uint64_t jit_fallbacks;
    _Atomic uint64_t registration_ns;
    _Atomic size_t live_instances;
    int source_fd;
    bool reservation_origin;
    GHashTable *jit_tbset;
    GHashTable *pending_tbset;
    GHashTable *committed_tbset;
    uint16_t key_exec_range_count;
    LatGuestElfRangeV2 key_exec_ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];
    char journal_epoch[33];
    uint64_t journal_id;
    _Atomic(LatKeyBitmap *) key_bitmap;
    struct LatAotV2ModuleStats *next;
} LatAotV2ModuleStats;

typedef struct LatAotV2TbsetEntry {
    uint64_t rva;
    uint32_t flags;
} LatAotV2TbsetEntry;

typedef struct LatAotV2RuntimeInstance {
    LatAotModuleInstanceV2 instance;
    LatAotV2RuntimeModule *runtime_module;
    /* The registry can expose this instance before discovery attaches stats. */
    _Atomic(LatAotV2ModuleStats *) stats;
    uint64_t guest_slots[LAT_AOT_V2_CONTEXT_GUEST_SLOT_LIMIT];
    uint64_t *guest_pages;
    size_t guest_page_storage_count;
    uint64_t guest_slot_count;
    uint64_t handled_invalidation_generation;
    struct LatAotV2RuntimeInstance *next;
} LatAotV2RuntimeInstance;

typedef struct LatAotV2HostModuleSnapshot {
    size_t count;
    LatAotV2RuntimeModule **modules;
    struct LatAotV2HostModuleSnapshot *retired_next;
} LatAotV2HostModuleSnapshot;

#define LAT_AOT_V2_TARGET_CACHE_BITS 16
#define LAT_AOT_V2_TARGET_CACHE_SIZE (1u << LAT_AOT_V2_TARGET_CACHE_BITS)

typedef struct LatAotV2TargetCacheEntry {
    target_ulong guest_pc;
    uint32_t cflags;
    uint32_t tb_flags;
    uint64_t generation;
    const void *host_address;
    LatAotModuleInstanceV2 *instance;
} LatAotV2TargetCacheEntry;

static LatAotRegistryV2 registry;
static LatAotV2RuntimeModule *runtime_modules;
static LatAotV2RuntimeInstance *runtime_instances;
static LatAotV2RuntimeInstance *runtime_instances_retired;
static LatAotV2RuntimeInstance *runtime_instances_free;
static _Atomic size_t runtime_instance_live_count;
static _Atomic size_t runtime_instance_retired_count;
static _Atomic size_t runtime_instance_free_count;
static _Atomic size_t runtime_instance_allocated_count;
static _Atomic(LatAotV2HostModuleSnapshot *) host_modules_current;
static LatAotV2HostModuleSnapshot *host_modules_retired;
static _Atomic size_t host_module_readers;
static _Atomic size_t host_modules_retired_count;
static _Atomic(LatAotV2ModuleStats *) module_stats;
extern int latx_wine;
static _Atomic size_t module_stats_count;
static bool prepared;
static _Atomic bool active;
_Atomic LatcAotV2DispatchState latc_aot_v2_dispatch_state;
bool latc_aot_v2_track_jit_handoffs;
static _Atomic uint64_t jit_handoff_limits;
/* Invalidates cached registry misses when module membership changes. */
static _Atomic uint64_t registry_generation = 1;
static const char tracked_nonfile_miss;
static bool registry_initialized;
static bool runtime_bound;
static LatGuestElfTrackerV2 *elf_tracker;
static pthread_mutex_t elf_tracker_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tbset_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t submission_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t submission_control_lock = PTHREAD_MUTEX_INITIALIZER;
#ifdef CONFIG_LOONGARCH_NEW_WORLD
static pthread_cond_t submission_control_cond = PTHREAD_COND_INITIALIZER;
static uint64_t submission_generation;
#endif
static bool submission_thread_started;
static _Atomic bool deferred_pending_keys;
static _Atomic unsigned deferred_flush_failures;
typedef struct LatAotV2PendingMapping {
    int fd;
    uint64_t mapping_id;
    uint64_t guest_start;
    uint64_t mapping_size;
    uint64_t file_offset;
    struct LatAotV2PendingMapping *next;
} LatAotV2PendingMapping;
typedef struct LatAotV2ElfProvenance {
    uint8_t sha256[32];
    uint64_t base;
    LatGuestElfRangeV2 range;
} LatAotV2ElfProvenance;
typedef struct LatAotV2SourceMapping {
    int fd;
    uint64_t mapping_id;
    bool reservation_origin;
    uint64_t guest_start;
    uint64_t mapping_size;
    uint64_t file_offset;
    bool provenance_recorded;
    struct LatAotV2SourceMapping *next;
} LatAotV2SourceMapping;
static LatAotV2PendingMapping *pending_mapping_head;
static _Atomic bool pending_key_discovery;
static _Atomic bool key_discovery_failed;
static LatAotV2PendingMapping **pending_mapping_tail = &pending_mapping_head;
static LatAotV2SourceMapping *source_mappings;
static GArray *elf_provenance;
static uint64_t next_source_mapping_id;
static bool read_mapped_guest_bytes(uint64_t addr, void *buffer, size_t len);
static __thread LatAotModuleInstanceV2 *aot_v2_current_instance;
static __thread uint64_t aot_v2_current_generation;
static __thread bool aot_v2_execution_active;
/* A retained reader is idle unless generated code is executing. */
static __thread LatAotModuleInstanceV2 *aot_v2_reader_instance;

static inline LatAotModuleInstanceV2 *aot_v2_execution_instance(void)
{
    return aot_v2_execution_active ? aot_v2_reader_instance : NULL;
}

static inline LatAotModuleInstanceV2 *aot_v2_idle_reader(void)
{
    return aot_v2_execution_active ? NULL : aot_v2_reader_instance;
}
static __thread LatAotV2TargetCacheEntry *aot_v2_target_cache;
static GPrivate target_cache_owner = G_PRIVATE_INIT(g_free);
static _Atomic uint64_t unattributed_aot_lookups;
static _Atomic uint64_t traced_lookup_rejects;
static uint64_t lookup_trace_limit(void);
static void trace_lookup_reject(const char *stage, target_ulong guest_pc,
                                uint32_t cflags,
                                LatAotV2ModuleStats *stats,
                                const LatAotTargetV2 *target);
static _Atomic uint64_t file_dispatch_misses;
static _Atomic uint64_t nonfile_dispatch_misses;
static _Atomic uint64_t unattributed_file_dispatch_misses;
static _Atomic uint64_t anonymous_dispatch_misses;
static _Atomic uint64_t unknown_dispatch_misses;
static _Atomic uint64_t coverage_image_id;
static _Atomic uint64_t coverage_snapshot_sequence;
static LatcCoverage *coverage_window;
static char *coverage_window_path;
static uint64_t coverage_window_image;
static uint64_t coverage_fork_cursor;
static _Atomic uint64_t coverage_mapping_epoch;
static __thread LatcCoverageProbe coverage_probe;
static GPrivate coverage_miss_cache = G_PRIVATE_INIT(g_free);
static _Atomic uint64_t traced_dispatch_misses;
static bool dispatch_miss_tracking;
static _Atomic uint64_t compiler_submissions;
static _Atomic uint64_t compiler_submission_failures;
static _Atomic uint64_t compiler_submission_duplicates;
static _Atomic uint64_t compiler_submission_throttled;
static _Atomic uint64_t compiler_request_sequence;
static bool aot_v2_strict;
static bool aot_v2_reject_miss;
/* Collect keys without loading provisional modules into the live process. */
static bool aot_v2_collect_only;
static bool key_journal_enabled;
static bool key_bitmap_enabled;
static bool deferred_keys;
static GHashTable *deferred_bitmaps;
static _Atomic uint64_t bitmap_commits;
static int key_journal_config_fd = -1;
static uint8_t key_journal_config_digest[32];
static pthread_mutex_t key_journal_lock = PTHREAD_MUTEX_INITIALIZER;
#define LAT_AOT_V2_PROTECTED_OBJECT_LIMIT 1024
typedef struct LatAotV2ProtectedObject {
    dev_t device;
    ino_t inode;
} LatAotV2ProtectedObject;
static pthread_mutex_t protected_object_lock = PTHREAD_MUTEX_INITIALIZER;
static LatAotV2ProtectedObject protected_objects[
    LAT_AOT_V2_PROTECTED_OBJECT_LIMIT];
static _Atomic size_t protected_object_count;
static char protected_journal_root[PATH_MAX + 1];
static bool protected_journal_root_initialized;

#define LATX_AOT_V2_SESSION_ID_ENV "LATX_AOT_V2_SESSION_ID"
#define LATX_AOT_V2_PARTICIPANT_ID_ENV "LATX_AOT_V2_PARTICIPANT_ID"
#define LATX_AOT_V2_SESSION_HEARTBEAT_MS_ENV \
    "LATX_AOT_V2_SESSION_HEARTBEAT_MS"
#define LATX_AOT_V2_TRACE_SESSION_ENV "LATX_AOT_V2_TRACE_SESSION"
#define LATX_AOT_V2_DEFER_WORKERS_ENV "LATX_AOT_V2_DEFER_WORKERS"

static pthread_mutex_t session_state_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t session_rpc_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool session_active;
static _Atomic bool session_attached;
static _Atomic int64_t session_last_refresh_us;
static bool session_thread_started;
static uint64_t session_id;
static uint64_t session_participant_id;
static _Atomic uint64_t session_token_counter;
static bool submit_runtime_tbsets(void);

static uint64_t session_token_new(void)
{
    uint64_t counter = atomic_fetch_add_explicit(
        &session_token_counter, 1, memory_order_relaxed) + 1;
    uint64_t token = ((uint64_t)(uint32_t)g_random_int() << 32) |
                     (uint32_t)g_random_int();
    token ^= ((uint64_t)(uint32_t)getpid() << 32) ^
             (uint64_t)g_get_monotonic_time() ^ counter;
    return token ? token : counter;
}

static bool session_heartbeat_deferred(void)
{
    return rcu_atfork_child_is_deferred() ||
        g_strcmp0(g_getenv("SBX_USER_NS"), "1") == 0 ||
        g_strcmp0(g_getenv(LATX_AOT_V2_DEFER_WORKERS_ENV), "1") == 0;
}

static bool session_env_token(const char *name, uint64_t *value)
{
    const char *text = getenv(name);
    if (!text || !*text) return false;
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(text, &end, 16);
    if (errno || !end || *end || !parsed) return false;
    *value = parsed;
    return true;
}

static void session_export_environment(void)
{
    char value[32];
    snprintf(value, sizeof(value), "%016llx",
             (unsigned long long)session_id);
    if (setenv(LATX_AOT_V2_SESSION_ID_ENV, value, 1)) {
        return;
    }
    snprintf(value, sizeof(value), "%016llx",
             (unsigned long long)session_participant_id);
    setenv(LATX_AOT_V2_PARTICIPANT_ID_ENV, value, 1);
}

static int session_heartbeat_interval_us(void)
{
    const char *text = getenv(LATX_AOT_V2_SESSION_HEARTBEAT_MS_ENV);
    unsigned long long milliseconds = 5000;
    if (text && *text) {
        char *end = NULL;
        errno = 0;
        unsigned long long parsed = strtoull(text, &end, 10);
        if (!errno && end && !*end && parsed >= 50 && parsed <= 600000) {
            milliseconds = parsed;
        }
    }
    return (int)milliseconds * 1000;
}

static bool session_refresh_once(void)
{
    if (!atomic_load_explicit(&session_active, memory_order_acquire)) {
        return false;
    }
    const char *socket = lat_aot_socket_path();
    if (!socket || !*socket) return false;
    char error[256] = {0};
    pthread_mutex_lock(&session_rpc_lock);
    bool heartbeat = atomic_load_explicit(&session_attached,
                                            memory_order_acquire);
    uint64_t current_session = session_id;
    uint64_t current_participant = session_participant_id;
    bool current_active = atomic_load_explicit(&session_active,
                                                memory_order_acquire);
    pthread_mutex_unlock(&session_rpc_lock);
    int result = -1;
    if (current_active) {
        result = heartbeat ?
            latcd_client_session_heartbeat(socket, current_session,
                                           current_participant, error,
                                           sizeof(error)) :
            latcd_client_session_attach(socket, current_session,
                                        current_participant, error,
                                        sizeof(error));
    }
    pthread_mutex_lock(&session_rpc_lock);
    atomic_store_explicit(&session_attached,
                          !result && current_active, memory_order_release);
    pthread_mutex_unlock(&session_rpc_lock);
    if (!result && getenv(LATX_AOT_V2_TRACE_SESSION_ENV)) {
        fprintf(stderr,
                "latx: AOT v2 session %s session=%016llx "
                "participant=%016llx monotonic_us=%" G_GINT64_FORMAT "\n",
                heartbeat ? "heartbeat" : "attach",
                (unsigned long long)current_session,
                (unsigned long long)current_participant,
                g_get_monotonic_time());
    }
    if (!result && current_active) {
        atomic_store_explicit(&session_last_refresh_us,
                              g_get_monotonic_time(), memory_order_release);
    }
    if (result && current_active && getenv("LATX_AOT_V2_REPORT")) {
        fprintf(stderr,
                "latx: AOT v2 session %s failed session=%016llx "
                "participant=%016llx: %s\n",
                heartbeat ? "heartbeat" : "attach",
                (unsigned long long)current_session,
                (unsigned long long)current_participant,
                error[0] ? error : "unknown error");
    }
    return result == 0;
}

static bool session_ensure_attached(void)
{
    if (!atomic_load_explicit(&session_attached, memory_order_acquire)) {
        return session_refresh_once();
    }
    int64_t last = atomic_load_explicit(&session_last_refresh_us,
                                        memory_order_acquire);
    int64_t now = g_get_monotonic_time();
    if (last && now - last < session_heartbeat_interval_us()) return true;
    return session_refresh_once();
}

static void *session_heartbeat_thread(void *opaque)
{
    (void)opaque;
    int interval = session_heartbeat_interval_us();
    int64_t next_refresh = g_get_monotonic_time() + interval;
    while (atomic_load_explicit(&session_active, memory_order_acquire)) {
        session_refresh_once();
        int64_t remaining;
        while (atomic_load_explicit(&session_active, memory_order_acquire) &&
               (remaining = next_refresh - g_get_monotonic_time()) > 0) {
            struct timespec delay = {
                .tv_sec = remaining / 1000000,
                .tv_nsec = (long)(remaining % 1000000) * 1000,
            };
            int error = clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
            if (error && error != EINTR) g_usleep((gulong)remaining);
        }
        next_refresh += interval;
        int64_t now = g_get_monotonic_time();
        if (next_refresh <= now) next_refresh = now + interval;
    }
    return NULL;
}

static void session_start_heartbeat_thread(void)
{
    pthread_mutex_lock(&session_state_lock);
    if (session_thread_started ||
        !atomic_load_explicit(&session_active, memory_order_acquire)) {
        pthread_mutex_unlock(&session_state_lock);
        return;
    }
    pthread_t thread;
    sigset_t set, oldset;
    sigfillset(&set);
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGFPE);
    sigdelset(&set, SIGILL);
    int error = pthread_sigmask(SIG_SETMASK, &set, &oldset);
    if (!error) {
        error = pthread_create(&thread, NULL, session_heartbeat_thread, NULL);
        pthread_sigmask(SIG_SETMASK, &oldset, NULL);
    }
    if (!error) {
        session_thread_started = true;
        pthread_detach(thread);
    } else if (getenv("LATX_AOT_V2_REPORT")) {
        fprintf(stderr, "latx: AOT v2 session worker unavailable: %s\n",
                strerror(error));
    }
    pthread_mutex_unlock(&session_state_lock);
}

static void session_initialize(void)
{
    if (key_bitmap_enabled || !effective_config_ready ||
        !latc_aot_v2_mapping_enabled()) return;
    pthread_mutex_lock(&session_state_lock);
    if (atomic_load_explicit(&session_active, memory_order_acquire)) {
        pthread_mutex_unlock(&session_state_lock);
        return;
    }
    bool inherited = session_env_token(LATX_AOT_V2_SESSION_ID_ENV,
                                       &session_id) &&
                     session_env_token(LATX_AOT_V2_PARTICIPANT_ID_ENV,
                                       &session_participant_id);
    if (!inherited) {
        session_id = session_token_new();
        session_participant_id = session_token_new();
    }
    session_export_environment();
    atomic_store_explicit(&session_attached, false, memory_order_release);
    atomic_store_explicit(&session_last_refresh_us, 0, memory_order_release);
    session_thread_started = false;
    atomic_store_explicit(&session_active, true, memory_order_release);
    pthread_mutex_unlock(&session_state_lock);
    if (getenv(LATX_AOT_V2_TRACE_SESSION_ENV)) {
        fprintf(stderr,
                "latx: AOT v2 session initialize inherited=%d "
                "session=%016llx participant=%016llx monotonic_us=%"
                G_GINT64_FORMAT "\n",
                inherited, (unsigned long long)session_id,
                (unsigned long long)session_participant_id,
                g_get_monotonic_time());
    }
    if (!session_heartbeat_deferred()) {
        session_start_heartbeat_thread();
    }
}

static void session_fork_child(void)
{
    if (!atomic_load_explicit(&session_active, memory_order_acquire)) return;
    pthread_mutex_lock(&session_state_lock);
    session_participant_id = session_token_new();
    atomic_store_explicit(&session_attached, false, memory_order_release);
    atomic_store_explicit(&session_last_refresh_us, 0, memory_order_release);
    session_thread_started = false;
    pthread_mutex_unlock(&session_state_lock);
    if (!session_heartbeat_deferred()) {
        session_start_heartbeat_thread();
    }
}

void latc_aot_v2_session_detach(void)
{
    int64_t detach_started_at_us = g_get_monotonic_time();
#ifndef CONFIG_LOONGARCH_NEW_WORLD
    submit_runtime_tbsets();
#endif
    if (!atomic_exchange_explicit(&session_active, false,
                                  memory_order_acq_rel)) {
        return;
    }
    const char *socket = lat_aot_socket_path();
    pthread_mutex_lock(&session_rpc_lock);
    if (socket && *socket && atomic_load_explicit(
            &session_attached, memory_order_acquire)) {
        char error[256] = {0};
        if (latcd_client_session_detach(socket, session_id,
                                        session_participant_id, error,
                                        sizeof(error)) &&
            getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr,
                    "latx: AOT v2 session detach failed session=%016llx "
                    "participant=%016llx: %s\n",
                    (unsigned long long)session_id,
                    (unsigned long long)session_participant_id,
                    error[0] ? error : "unknown error");
        }
    }
    atomic_store_explicit(&session_attached, false, memory_order_release);
    atomic_store_explicit(&session_last_refresh_us, 0, memory_order_release);
    pthread_mutex_unlock(&session_rpc_lock);
    if (getenv(LATX_AOT_V2_TRACE_SESSION_ENV)) {
        fprintf(stderr,
                "latx: AOT v2 session event=exit session=%016llx "
                "participant=%016llx wall_ms=%" G_GINT64_FORMAT
                " monotonic_us=%" G_GINT64_FORMAT "\n",
                (unsigned long long)session_id,
                (unsigned long long)session_participant_id,
                (g_get_monotonic_time() - detach_started_at_us) / 1000,
                g_get_monotonic_time());
    }
}

static bool session_env_reserved(const char *entry)
{
    const char *names[] = {
        LATX_AOT_V2_SESSION_ID_ENV,
        LATX_AOT_V2_PARTICIPANT_ID_ENV,
        LATX_AOT_V2_SESSION_HEARTBEAT_MS_ENV,
        LATX_AOT_V2_TRACE_SESSION_ENV,
        LATX_AOT_V2_DEFER_WORKERS_ENV,
    };
    for (size_t i = 0; i < G_N_ELEMENTS(names); i++) {
        size_t length = strlen(names[i]);
        if (!strncmp(entry, names[i], length) && entry[length] == '=') {
            return true;
        }
    }
    return false;
}

static bool aot_v2_env_reserved(const char *entry)
{
    return g_str_has_prefix(entry, "LATX_AOT_V2=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_CACHE_DIR=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_LATCD_SOCKET=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_MODULE=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_DEFERRED_KEYS=");
}

static bool coverage_env_reserved(const char *entry)
{
    return g_str_has_prefix(entry, LATC_COVERAGE_ENV "=") ||
           g_str_has_prefix(entry, LATC_COVERAGE_PREVIOUS_ENV "=");
}

char **latc_aot_v2_prepare_exec_env(char **envp)
{
    bool session = atomic_load_explicit(&session_active, memory_order_acquire);
    if (!deferred_keys && !session && !coverage_window_path) {
        return envp;
    }
    size_t count = 0;
    while (envp && envp[count]) count++;
    char **prepared = g_new0(char *, count + 16 +
                             (coverage_window_path ? 2 : 0));
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        if ((deferred_keys && aot_v2_env_reserved(envp[i])) ||
            coverage_env_reserved(envp[i]) ||
            session_env_reserved(envp[i])) continue;
        prepared[used++] = envp[i];
    }
    if (coverage_window_path) {
        prepared[used++] = g_strdup_printf(LATC_COVERAGE_ENV "=%s",
                                           coverage_window_path);
        prepared[used++] = g_strdup_printf(LATC_COVERAGE_PREVIOUS_ENV "=%llu",
            (unsigned long long)coverage_window_image);
    }
    if (deferred_keys) {
        prepared[used++] = g_strdup("LATX_AOT_V2=1");
        prepared[used++] = g_strdup_printf("LATX_AOT_V2_CACHE_DIR=%s",
                                           lat_aot_cache_path());
    }
    if (session) {
        uint64_t current_session, current_participant;
        pthread_mutex_lock(&session_state_lock);
        current_session = session_id;
        current_participant = session_participant_id;
        pthread_mutex_unlock(&session_state_lock);
        prepared[used++] = g_strdup_printf(
            LATX_AOT_V2_SESSION_ID_ENV "=%016llx",
            (unsigned long long)current_session);
        prepared[used++] = g_strdup_printf(
            LATX_AOT_V2_PARTICIPANT_ID_ENV "=%016llx",
            (unsigned long long)current_participant);
        const char *heartbeat = getenv(LATX_AOT_V2_SESSION_HEARTBEAT_MS_ENV);
        if (heartbeat && *heartbeat) {
            prepared[used++] = g_strdup_printf(
                LATX_AOT_V2_SESSION_HEARTBEAT_MS_ENV "=%s", heartbeat);
        }
        const char *trace = getenv(LATX_AOT_V2_TRACE_SESSION_ENV);
        if (trace && *trace) {
            prepared[used++] = g_strdup_printf(
                LATX_AOT_V2_TRACE_SESSION_ENV "=%s", trace);
        }
    }
    prepared[used] = NULL;
    return prepared;
}

void latc_aot_v2_release_exec_env(char **original, char **prepared)
{
    if (!prepared || prepared == original) return;
    for (size_t i = 0; prepared[i]; i++) {
        if ((deferred_keys && aot_v2_env_reserved(prepared[i])) ||
            session_env_reserved(prepared[i]) ||
            coverage_env_reserved(prepared[i])) {
            g_free(prepared[i]);
        }
    }
    g_free(prepared);
}

static bool add_protected_object_locked(const struct stat *st)
{
    size_t count = atomic_load_explicit(&protected_object_count, memory_order_relaxed);
    for (size_t i = 0; i < count; i++) {
        if (protected_objects[i].device == st->st_dev &&
            protected_objects[i].inode == st->st_ino) {
            return true;
        }
    }
    if (count == LAT_AOT_V2_PROTECTED_OBJECT_LIMIT) {
        return false;
    }
    protected_objects[count] =
        (LatAotV2ProtectedObject){ .device = st->st_dev, .inode = st->st_ino };
    atomic_store_explicit(&protected_object_count, count + 1, memory_order_release);
    return true;
}

static bool protected_object_locked(const struct stat *st)
{
    size_t count = atomic_load_explicit(&protected_object_count, memory_order_relaxed);
    for (size_t i = 0; i < count; i++) {
        if (protected_objects[i].device == st->st_dev &&
            protected_objects[i].inode == st->st_ino) {
            return true;
        }
    }
    return false;
}

static bool initialize_protected_journal_root_locked(void)
{
    if (protected_journal_root_initialized) {
        return protected_journal_root[0] != '\0';
    }
    const char *cache = lat_aot_cache_path();
    if (!cache || !*cache) return false;
    char *path = g_build_filename(cache, ".journals", NULL);
    if (realpath(path, protected_journal_root)) {
        protected_journal_root_initialized = true;
    }
    g_free(path);
    return protected_journal_root[0] != '\0';
}

static bool protected_path_prefix(const char *path)
{
    size_t length = strlen(protected_journal_root);

    return !strncmp(path, protected_journal_root, length) &&
        (path[length] == '\0' || path[length] == '/');
}

bool latc_aot_v2_record_journal_epoch(const char *epoch, bool packed)
{
    const char *cache = lat_aot_cache_path();
    char path[PATH_MAX + 1];
    bool ok = cache && epoch && strlen(epoch) == 32;

    pthread_mutex_lock(&protected_object_lock);
    ok = ok && initialize_protected_journal_root_locked();
    if (ok) {
        struct stat st;
        ok = !stat(protected_journal_root, &st) &&
             add_protected_object_locked(&st);
    }
    const char *entries[] = { "", "keys", "registration", "config", "source" };
    for (size_t i = 0; ok && i < G_N_ELEMENTS(entries); i++) {
        if (packed && i == 3) {
            break;
        }
        int length = entries[i][0] ?
            snprintf(path, sizeof(path), "%s/%s/%s", protected_journal_root,
                     epoch, entries[i]) :
            snprintf(path, sizeof(path), "%s/%s", protected_journal_root, epoch);
        struct stat st;
        ok = length > 0 && (size_t)length < sizeof(path);
        if (ok && stat(path, &st)) {
            ok = !strcmp(entries[i], "source") && errno == ENOENT;
            if (ok) {
                length = snprintf(path, sizeof(path), "%s/%s/%s",
                    protected_journal_root, epoch, LATCD_JOURNAL_SOURCE_PATH);
                ok = length > 0 && (size_t)length < sizeof(path) && !stat(path, &st);
            }
        }
        ok = ok && add_protected_object_locked(&st);
    }
    pthread_mutex_unlock(&protected_object_lock);
    return ok;
}

bool latc_aot_v2_path_is_protected(const char *host_path)
{
    char resolved[PATH_MAX + 1];
    bool protected = false;

    /* The journal root must be protected even before its first epoch. */
    const char *cache = lat_aot_cache_path();
    if (!cache || !*cache || !host_path || !*host_path) {
        return false;
    }
    pthread_mutex_lock(&protected_object_lock);
    if (initialize_protected_journal_root_locked()) {
        if (realpath(host_path, resolved) && protected_path_prefix(resolved)) {
            protected = true;
        } else {
            char parent[PATH_MAX + 1];
            struct stat st;
            size_t length = strlen(host_path);
            if (length < sizeof(parent)) {
                memcpy(parent, host_path, length + 1);
                char *slash = strrchr(parent, '/');
                if (slash) {
                    if (slash == parent) slash[1] = '\0';
                    else *slash = '\0';
                    protected = realpath(parent, resolved) &&
                        protected_path_prefix(resolved);
                }
            }
            protected = protected || (!stat(host_path, &st) &&
                                       protected_object_locked(&st));
        }
    }
    pthread_mutex_unlock(&protected_object_lock);
    return protected;
}

bool latc_aot_v2_fd_is_protected(int host_fd)
{
    struct stat st;
    bool protected;

    if (host_fd < 0 ||
        !atomic_load_explicit(&protected_object_count, memory_order_acquire) ||
        fstat(host_fd, &st)) {
        return false;
    }
    pthread_mutex_lock(&protected_object_lock);
    protected = protected_object_locked(&st);
    pthread_mutex_unlock(&protected_object_lock);
    return protected;
}

typedef struct LatAotV2KeyRetry {
    CPUState *cpu;
    target_ulong pc;
    target_ulong outer_pc;
    target_ulong resume_pc;
    uint32_t resume_cflags;
    uint32_t cflags;
    uint32_t outer_cflags;
    bool scope_active;
    bool atomic_step;
    bool pending;
    bool resume_jrra;
} LatAotV2KeyRetry;
static __thread LatAotV2KeyRetry key_retry;

static const char *cached_trace_tb_pc;
static const char *cached_trace_tb_mask;
static const char *cached_trace_key;
static const char *cached_disabled_exec_source;
static const char *cached_exec_source_only;
static bool cached_disable_exec;
static bool cached_trace_jit_generated;
static bool cached_disable_jrra_stack;
static bool cached_trace_lookup;
static bool cached_filter_exec_source;

bool latc_aot_v2_coverage_configured(void)
{
    return coverage_window != NULL;
}

static bool coverage_open(void)
{
    return coverage_window_image && latc_coverage_is_open(coverage_window);
}

static LatcCoverageEvent *coverage_event(LatcCoverageKind kind, uint64_t a,
                                         uint64_t b, uint64_t c, uint64_t d,
                                         uint64_t e, uint64_t f)
{
    if ((kind >= LATC_COVERAGE_MAP && kind <= LATC_COVERAGE_REMAP) ||
        kind == LATC_COVERAGE_WRITE) {
        atomic_fetch_add_explicit(&coverage_mapping_epoch, 1,
                                  memory_order_relaxed);
    }
    return latc_coverage_event(coverage_window, kind, coverage_window_image,
                               a, b, c, d, e, f);
}

static void coverage_new_image(uint64_t previous, uint64_t fork_cursor)
{
    if (!coverage_window) {
        return;
    }
    coverage_probe.slot = latc_coverage_add_thread(coverage_window, 0,
                                                     getpid(), qemu_get_thread_id());
    coverage_probe.window = &coverage_window->window;
    coverage_window_image = coverage_probe.slot ? coverage_probe.slot->image : 0;
    if (coverage_window_image) {
        int64_t now = g_get_monotonic_time();
        struct stat ns;
        char self[32];
        ssize_t n = readlink("/proc/self", self, sizeof(self) - 1);
        uint64_t proc_pid = 0;
        if (n > 0) {
            self[n] = '\0';
            proc_pid = g_ascii_strtoull(self, NULL, 10);
        }
        uint64_t inode = stat("/proc/self/ns/pid", &ns) == 0 ? ns.st_ino : 0;
        coverage_event(LATC_COVERAGE_IMAGE, previous, fork_cursor, proc_pid,
                       inode, now, 0);
    }
}

void latc_aot_v2_observe_fork_locked(void)
{
    if (coverage_window_image) {
        /* Capture the parent's address space before it can change again. */
        coverage_fork_cursor = 1 + atomic_load_explicit(
            &coverage_window->event_count, memory_order_relaxed);
    }
}

void latc_aot_v2_observe_map(uint64_t start, uint64_t len, int prot,
                            int fd, uint64_t offset, bool file_copy)
{
    if (coverage_open()) {
        struct stat st = { 0 };
        if (fd >= 0 && fstat(fd, &st)) {
            atomic_fetch_add_explicit(&coverage_window->errors, 1,
                                      memory_order_relaxed);
            return;
        }
        coverage_event(LATC_COVERAGE_MAP, start, len, offset, st.st_dev,
                       st.st_ino, (unsigned)prot |
                       (file_copy ? LATC_COVERAGE_MAP_FILE_COPY : 0));
    }
}

void latc_aot_v2_observe_unmap(uint64_t start, uint64_t len)
{
    if (coverage_open()) {
        coverage_event(LATC_COVERAGE_UNMAP, start, len, 0, 0, 0, 0);
    }
}

void latc_aot_v2_observe_protect(uint64_t start, uint64_t len, int prot)
{
    if (coverage_open()) {
        coverage_event(LATC_COVERAGE_PROTECT, start, len, (unsigned)prot, 0, 0, 0);
    }
}

void latc_aot_v2_observe_remap(uint64_t old_start, uint64_t old_len,
                              uint64_t start, uint64_t len, bool keep_old,
                              int prot)
{
    if (coverage_open()) {
        coverage_event(LATC_COVERAGE_REMAP, old_start, old_len, start, len,
                       keep_old, (unsigned)prot);
    }
}

static void coverage_init(void)
{
    const char *path = getenv(LATC_COVERAGE_ENV);
    struct stat st;

    if (!path) {
        return;
    }
#if !defined(CONFIG_LATX_FAST_JMPCACHE) || defined(CONFIG_LATX_GLUE_MASK)
    fprintf(stderr, "latx: unsupported jump cache for coverage observation\n");
    exit(EXIT_FAILURE);
#endif
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 077) ||
        st.st_size != (off_t)sizeof(*coverage_window)) {
        fprintf(stderr, "latx: invalid coverage window file: %s\n", path);
        exit(EXIT_FAILURE);
    }
    coverage_window = mmap(NULL, sizeof(*coverage_window), PROT_READ | PROT_WRITE,
                            MAP_SHARED, fd, 0);
    close(fd);
    if (coverage_window == MAP_FAILED ||
        coverage_window->magic != LATC_COVERAGE_MAGIC ||
        coverage_window->size != sizeof(*coverage_window)) {
        fprintf(stderr, "latx: cannot attach coverage window: %s\n", path);
        exit(EXIT_FAILURE);
    }
    coverage_window_path = g_strdup(path);
    const char *previous = getenv(LATC_COVERAGE_PREVIOUS_ENV);
    char *end = NULL;
    uint64_t predecessor = previous ? g_ascii_strtoull(previous, &end, 10) : 0;
    if (previous && (!predecessor || end == previous || *end ||
                     predecessor > LATC_COVERAGE_MAX_THREADS)) {
        fprintf(stderr, "latx: invalid coverage predecessor\n");
        exit(EXIT_FAILURE);
    }
    coverage_new_image(predecessor, 0);
}

static LatcCoverageThread *coverage_thread(CPUArchState *env)
{
    if (!coverage_window_image) {
        return NULL;
    }
    if (!coverage_probe.slot) {
        coverage_probe.slot = latc_coverage_add_thread(coverage_window,
            coverage_window_image, getpid(), qemu_get_thread_id());
        coverage_probe.window = &coverage_window->window;
    }
#ifdef CONFIG_LATX_FAST_JMPCACHE
    env->aot_v2_coverage_probe = coverage_probe.slot ? &coverage_probe : NULL;
#else
    (void)env;
#endif
    return coverage_probe.slot;
}

static void coverage_c_hit(CPUArchState *env)
{
    LatcCoverageThread *slot = coverage_thread(env);
    if (slot && coverage_open()) {
        latc_coverage_increment(&slot->c_hits);
    }
}

void latc_aot_v2_consume_environment(void)
{
    coverage_init();
    if (!latc_aot_v2_mapping_enabled()) {
        atomic_store_explicit(&latc_aot_v2_dispatch_state,
                              LATC_AOT_V2_DISPATCH_EMPTY_ELF, memory_order_release);
    }
    cached_disable_jrra_stack = getenv("LATX_AOT_V2_DISABLE_JRRA_STACK") != NULL;
    if (cached_disable_jrra_stack) {
        option_jr_ra_stack = 0;
    }
    aot_v2_strict = getenv("LATX_AOT_V2_STRICT") != NULL;
    aot_v2_reject_miss = getenv("LATC_STRICT_AOT") != NULL;
    const char *collect_only = getenv("LATX_AOT_V2_COLLECT_ONLY");
    aot_v2_collect_only = collect_only && *collect_only;
    key_journal_enabled = getenv("LATX_AOT_V2_KEY_JOURNAL") != NULL;
    const char *deferred = getenv("LATX_AOT_V2_DEFERRED_KEYS");
    deferred_keys = deferred ? lat_aot_cache_path() && !strcmp(deferred, "1") :
        lat_aot_deferred_cache();
    key_bitmap_enabled = deferred_keys;
    cached_disable_exec = getenv("LATX_AOT_V2_DISABLE_EXEC") != NULL;
    /* Deferred collection can bypass the dispatcher on cold starts. Keep
     * that path unless the caller explicitly requests miss accounting. */
    dispatch_miss_tracking = latc_aot_v2_mapping_enabled() &&
        !aot_v2_collect_only && !cached_disable_exec &&
        (getenv("LATX_AOT_V2_TRACE_MISSES") ||
         getenv("LATX_AOT_V2_TRACK_MISSES") ||
         (!deferred_keys && getenv("LATX_AOT_V2_REPORT")));
    cached_trace_tb_pc = getenv("LATC_TRACE_TB_PC");
    cached_trace_tb_mask = getenv("LATC_TRACE_TB_MASK");
    cached_trace_key = getenv("LATC_TRACE_KEY");
    cached_trace_lookup = getenv("LATX_AOT_V2_TRACE_LOOKUP") != NULL;
    cached_disabled_exec_source = getenv("LATX_AOT_V2_DISABLE_EXEC_SOURCE");
    cached_exec_source_only = getenv("LATX_AOT_V2_EXEC_SOURCE_ONLY");
    cached_filter_exec_source =
        (cached_disabled_exec_source && *cached_disabled_exec_source) ||
        (cached_exec_source_only && *cached_exec_source_only);
    const char *trace_jit = getenv("LATX_AOT_V2_TRACE_JIT_GENERATED");
    cached_trace_jit_generated = trace_jit && !strcmp(trace_jit, "1");
    latc_aot_v2_track_jit_handoffs = deferred_keys && !coverage_window &&
        !aot_v2_strict && !aot_v2_reject_miss;
}

void latc_aot_v2_note_jit_handoff_limit(void)
{
    atomic_fetch_add_explicit(&jit_handoff_limits, 1, memory_order_relaxed);
}

bool latc_aot_v2_strict_enabled(void)
{
    return aot_v2_strict;
}

static uint32_t aot_v2_semantic_flags(uint32_t cflags)
{
    (void)cflags;
    return LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;
}

typedef struct LatcCoverageMissCacheEntry {
    LatcCoverageEvent *event;
    uint64_t epoch;
} LatcCoverageMissCacheEntry;

#define LATC_COVERAGE_MISS_CACHE_BITS 14
#define LATC_COVERAGE_MISS_CACHE_SIZE (1U << LATC_COVERAGE_MISS_CACHE_BITS)

static LatcCoverageEvent *coverage_miss_locked(target_ulong pc, uint32_t cflags)
{
    LatcCoverageMissCacheEntry *entries = g_private_get(&coverage_miss_cache);
    if (!entries) {
        entries = g_new0(LatcCoverageMissCacheEntry,
                         LATC_COVERAGE_MISS_CACHE_SIZE);
        g_private_set(&coverage_miss_cache, entries);
    }
    uint64_t mixed = (pc ^ (pc >> 17)) * UINT64_C(0x9e3779b97f4a7c15);
    size_t hash = mixed >> (64 - LATC_COVERAGE_MISS_CACHE_BITS);
    LatcCoverageMissCacheEntry *entry = &entries[hash];
    uint64_t epoch = atomic_load_explicit(&coverage_mapping_epoch,
                                          memory_order_relaxed);
    LatcCoverageEvent *event = entry->event;
    if (event && entry->epoch == epoch && event->image == coverage_window_image &&
        event->data[0] == pc && event->data[3] == cflags) {
        return event;
    }
    event = coverage_event(LATC_COVERAGE_MISS, pc, aot_v2_semantic_flags(cflags),
                           page_get_flags(pc), cflags, 0, 0);
    *entry = (LatcCoverageMissCacheEntry){ event, epoch };
    return event;
}

void latc_aot_v2_observe_miss(target_ulong pc, uint32_t cflags)
{
    if (!coverage_open()) {
        return;
    }
    /* Serialize the classification with successful guest mapping changes. */
    mmap_lock();
    if (coverage_open()) {
        LatcCoverageEvent *event = coverage_miss_locked(pc, cflags);
        if (event) {
            event->data[4]++;
        }
    }
    mmap_unlock();
}

void *latc_aot_v2_observe_fast_miss(CPUArchState *env, target_ulong pc,
                                    uint32_t cflags)
{
    if (!coverage_open() || !coverage_thread(env)) {
        return NULL;
    }
    /* Reuse a counter only within this image, thread and mapping epoch. */
    mmap_lock();
    LatcCoverageEvent *event = coverage_open() ?
        coverage_miss_locked(pc, cflags) : NULL;
    mmap_unlock();
    return event ? &event->data[5] : NULL;
}

static _Atomic uint64_t invalidated_instances;
static _Atomic uint64_t invalidated_exec_ranges;
static _Atomic uint64_t revalidated_instances;
static _Atomic uint64_t revalidation_failures;
static _Atomic uint64_t revalidation_changed_code;

static void schedule_runtime_tbset_submission(void);
static _Atomic int submission_channel = -1;

void latc_aot_v2_prepare_submission_channel(void)
{
    if (key_bitmap_enabled || !effective_config_ready ||
        !latc_aot_v2_mapping_enabled() ||
        aot_v2_strict || aot_v2_reject_miss) {
        return;
    }
    pthread_mutex_lock(&submission_lock);
    if (submission_channel < 0) {
        char error[256];
        submission_channel = lat_aot_open_channel(error, sizeof(error));
        if (submission_channel < 0 && getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr, "latx: AOT v2 submission channel unavailable: %s\n",
                    error);
        }
    }
    pthread_mutex_unlock(&submission_lock);
}

static bool next_compiler_request_id(uint64_t *request_id)
{
    uint64_t sequence = atomic_fetch_add(&compiler_request_sequence, 1) + 1;
    const char *text = getenv("LATX_AOT_V2_MAX_SUBMISSIONS");
    if (text && *text) {
        char *end = NULL;
        errno = 0;
        unsigned long long limit = strtoull(text, &end, 10);
        if (!errno && end && !*end && sequence > limit) {
            atomic_fetch_add(&compiler_submission_throttled, 1);
            return false;
        }
    }
    *request_id = ((uint64_t)getpid() << 32) ^ sequence;
    return true;
}

static _Atomic uint64_t invalidation_reasons[4];
static _Atomic uint64_t signal_pc_lookups;
static _Atomic uint64_t signal_pc_hits;
static _Atomic uint64_t signal_pc_misses;

typedef struct LatAotV2SignalRecovery {
    uintptr_t host_pc;
    target_ulong guest_begin;
    target_ulong guest_end;
    int32_t stack_pointer_delta;
    bool invalidate_all;
} LatAotV2SignalRecovery;

static _Thread_local LatAotV2SignalRecovery signal_recovery;
static _Thread_local volatile sig_atomic_t signal_recovery_pending;
static _Atomic uint64_t signal_invalidation_overlaps;
static _Atomic uint64_t signal_last_guest_pc;
static _Atomic uint64_t signal_last_generation;
static _Atomic uint64_t signal_last_guest_begin;
static _Atomic uint64_t signal_last_guest_end;
static _Atomic uint64_t signal_last_source[4];
static _Atomic(LatAotModuleInstanceV2 *) signal_invalidation_test_instance;
static _Atomic unsigned int signal_invalidation_test_state;
static bool signal_invalidation_test;
static bool signal_invalidation_test_worker_started;

typedef struct LatAotV2SignalDebugSnapshot {
    const void *instance;
    const void *instance_module;
    const void *runtime_module;
    const void *runtime_loaded;
    uintptr_t instance_text_begin;
    uintptr_t instance_text_end;
    uintptr_t runtime_text_begin;
    uintptr_t runtime_text_end;
    uint64_t guest_begin;
    uint64_t guest_end;
    uint64_t generation;
    uint32_t readers;
    int active;
    bool execution_active;
    bool module_match;
} LatAotV2SignalDebugSnapshot;

static bool signal_diagnostic_enabled(void)
{
    return getenv("LATX_AOT_V2_REPORT") ||
           getenv("LATX_AOT_V2_TEST_SIGNAL_DIAGNOSTIC");
}

static LatAotV2SignalDebugSnapshot capture_signal_debug_snapshot(
    LatAotModuleInstanceV2 *instance,
    LatAotV2RuntimeModule *runtime_module)
{
    const LatAotLoadedModuleV2 *instance_module =
        instance ? instance->module : NULL;
    const LatAotModuleV2 *instance_descriptor =
        instance_module ? instance_module->descriptor : NULL;
    const LatAotModuleV2 *runtime_descriptor =
        runtime_module ? runtime_module->loaded.descriptor : NULL;

    return (LatAotV2SignalDebugSnapshot) {
        .instance = instance,
        .instance_module = instance_module,
        .runtime_module = runtime_module,
        .runtime_loaded = runtime_module ? &runtime_module->loaded : NULL,
        .instance_text_begin = instance_descriptor ?
            (uintptr_t)instance_descriptor->text_begin : 0,
        .instance_text_end = instance_descriptor ?
            (uintptr_t)instance_descriptor->text_end : 0,
        .runtime_text_begin = runtime_descriptor ?
            (uintptr_t)runtime_descriptor->text_begin : 0,
        .runtime_text_end = runtime_descriptor ?
            (uintptr_t)runtime_descriptor->text_end : 0,
        .guest_begin = instance ? instance->guest_begin : 0,
        .guest_end = instance ? instance->guest_end : 0,
        .generation = instance ? atomic_load_explicit(
            &instance->generation, memory_order_acquire) : 0,
        .readers = instance ? atomic_load_explicit(
            &instance->readers, memory_order_acquire) : 0,
        .active = instance ? atomic_load_explicit(
            &instance->active, memory_order_acquire) : 0,
        .execution_active = aot_v2_execution_active,
        .module_match = instance_module && runtime_module &&
            instance_module == &runtime_module->loaded,
    };
}

static void report_signal_debug_snapshot(
    const char *event, const char *reason, uintptr_t host_pc,
    uintptr_t searched_pc, bool diagnostic_reader_held,
    const LatAotV2SignalDebugSnapshot *snapshot)
{
    fprintf(stderr,
            "latx: AOT v2 signal %s reason=%s host_pc=0x%llx "
            "searched_pc=0x%llx execution_active=%d instance=%p "
            "instance_module=%p instance_active=%d "
            "instance_generation=%llu instance_readers=%u "
            "diagnostic_reader_held=%d guest_range=0x%llx-0x%llx "
            "instance_text=0x%llx-0x%llx runtime_module=%p "
            "runtime_loaded=%p runtime_text=0x%llx-0x%llx "
            "module_match=%d\n",
            event ? event : "unknown", reason ? reason : "unknown",
            (unsigned long long)host_pc,
            (unsigned long long)searched_pc, snapshot->execution_active,
            (void *)snapshot->instance, (void *)snapshot->instance_module,
            snapshot->active, (unsigned long long)snapshot->generation,
            snapshot->readers, diagnostic_reader_held,
            (unsigned long long)snapshot->guest_begin,
            (unsigned long long)snapshot->guest_end,
            (unsigned long long)snapshot->instance_text_begin,
            (unsigned long long)snapshot->instance_text_end,
            (void *)snapshot->runtime_module,
            (void *)snapshot->runtime_loaded,
            (unsigned long long)snapshot->runtime_text_begin,
            (unsigned long long)snapshot->runtime_text_end,
            snapshot->module_match);
}

static uint64_t discovered_elfs;

void latc_aot_v2_fork_start(void)
{
    pthread_mutex_lock(&elf_tracker_lock);
    pthread_mutex_lock(&submission_control_lock);
    pthread_mutex_lock(&submission_lock);
    /* Runtime submission refreshes its session with submission_lock held. */
    pthread_mutex_lock(&session_rpc_lock);
    pthread_mutex_lock(&key_journal_lock);
    pthread_mutex_lock(&tbset_lock);
    /* Guest path and fd checks can race with fork, even with no daemon. */
    pthread_mutex_lock(&protected_object_lock);
}

void latc_aot_v2_fork_end(CPUState *cpu, bool child)
{
    pthread_mutex_unlock(&protected_object_lock);
    if (!child) {
        pthread_mutex_unlock(&tbset_lock);
        pthread_mutex_unlock(&key_journal_lock);
        pthread_mutex_unlock(&session_rpc_lock);
        pthread_mutex_unlock(&submission_lock);
        pthread_mutex_unlock(&submission_control_lock);
        pthread_mutex_unlock(&elf_tracker_lock);
        return;
    }

    /*
     * fork_start holds both writer-side locks, so every immutable module,
     * registry snapshot and guest mapping inherited by the child is stable.
     * Reader counts can include threads that only exist in the parent; reset
     * those counts before allowing the single child thread to use AOT again.
     */
    if (registry_initialized) {
        atomic_store_explicit(&registry.readers, 0, memory_order_release);
    }
    atomic_store_explicit(&host_module_readers, 0, memory_order_release);
    for (LatAotV2RuntimeInstance *runtime = runtime_instances; runtime;
         runtime = runtime->next) {
        atomic_store_explicit(&runtime->instance.readers, 0,
                              memory_order_release);
    }
    for (LatAotV2RuntimeInstance *runtime = runtime_instances_retired; runtime;
         runtime = runtime->next) {
        atomic_store_explicit(&runtime->instance.readers, 0,
                              memory_order_release);
    }
    atomic_fetch_add_explicit(&registry_generation, 1, memory_order_release);
    if (getenv("LATX_AOT_V2_REPORT") &&
        atomic_load_explicit(&active, memory_order_acquire)) {
        static const char message[] =
            "latx: AOT v2 fork child retained AOT\n";
        ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
        (void)written;
    }
    aot_v2_current_instance = NULL;
    aot_v2_current_generation = 0;
    aot_v2_execution_active = false;
    aot_v2_reader_instance = NULL;
    g_private_replace(&target_cache_owner, NULL);
    aot_v2_target_cache = NULL;
    signal_recovery_pending = 0;
    /* Mappings are inherited, but the child's coverage starts at fork. */
    atomic_store(&unattributed_aot_lookups, 0);
    atomic_store(&file_dispatch_misses, 0);
    atomic_store(&nonfile_dispatch_misses, 0);
    atomic_store(&unattributed_file_dispatch_misses, 0);
    atomic_store(&anonymous_dispatch_misses, 0);
    atomic_store(&unknown_dispatch_misses, 0);
    atomic_store(&coverage_image_id, 0);
    atomic_store(&coverage_snapshot_sequence, 0);
    coverage_new_image(coverage_window_image, coverage_fork_cursor);
    atomic_store(&revalidation_changed_code, 0);
    atomic_store(&traced_dispatch_misses, 0);
    for (LatAotV2ModuleStats *stats = atomic_load(&module_stats); stats;
         stats = stats->next) {
        atomic_store(&stats->aot_lookups, 0);
        atomic_store(&stats->jit_fallbacks, 0);
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(invalidation_reasons); i++) {
        atomic_store(&invalidation_reasons[i], 0);
    }
    submission_thread_started = false;
    memset(&key_retry, 0, sizeof(key_retry));
#ifdef CONFIG_LATX_FAST_JMPCACHE
    if (cpu) {
        latx_aot_v2_fast_jmp_cache_set_context(cpu, NULL);
        latx_aot_v2_fast_jmp_cache_forget_slots(cpu);
        ((CPUArchState *)cpu->env_ptr)->aot_v2_coverage_probe = NULL;
        latx_fast_jmp_cache_clear_all(cpu);
    }
#else
    (void)cpu;
#endif

    pthread_mutex_unlock(&tbset_lock);
    pthread_mutex_unlock(&key_journal_lock);
    pthread_mutex_unlock(&session_rpc_lock);
    pthread_mutex_unlock(&submission_lock);
    pthread_mutex_unlock(&submission_control_lock);
    pthread_mutex_unlock(&elf_tracker_lock);
    session_fork_child();
}

enum {
    LAT_AOT_V2_SIGNAL_TEST_IDLE,
    LAT_AOT_V2_SIGNAL_TEST_READER,
    LAT_AOT_V2_SIGNAL_TEST_WRITER,
    LAT_AOT_V2_SIGNAL_TEST_DONE,
};

static int register_discovered_module(const LatGuestElfInfoV2 *info,
                                      LatAotV2RuntimeInstance **instance,
                                      char *error, size_t error_size);
static int verify_discovered_exec_mapping(int fd,
                                           const LatGuestElfInfoV2 *info,
                                           void *opaque);
static void digest_hex(const uint8_t digest[32], char output[65]);

static void recycle_retired_instances_locked(void);

static uint64_t available_aot_features(void)
{
    unsigned long hwcap = qemu_getauxval(AT_HWCAP);
    const char *override = getenv("LATX_AOT_V2_TEST_HWCAP");
    if (override && *override) {
        char *end = NULL;
        errno = 0;
        unsigned long parsed = strtoul(override, &end, 0);
        if (!errno && end && !*end) {
            hwcap = parsed;
        }
    }
    uint64_t features = 0;
    if (hwcap & HWCAP_LOONGARCH_LBT_X86) {
        features |= LAT_AOT_FEATURE_LBT;
    }
    if (hwcap & HWCAP_LOONGARCH_LSX) {
        features |= LAT_AOT_FEATURE_LSX;
    }
    if (hwcap & HWCAP_LOONGARCH_LASX) {
        features |= LAT_AOT_FEATURE_LASX;
    }
    return features;
}

static int compare_host_module(const void *left, const void *right)
{
    const LatAotV2RuntimeModule *a =
        *(LatAotV2RuntimeModule *const *)left;
    const LatAotV2RuntimeModule *b =
        *(LatAotV2RuntimeModule *const *)right;
    uintptr_t a_begin = (uintptr_t)a->loaded.descriptor->text_begin;
    uintptr_t b_begin = (uintptr_t)b->loaded.descriptor->text_begin;
    return a_begin < b_begin ? -1 : a_begin > b_begin;
}

static void free_host_module_snapshot(LatAotV2HostModuleSnapshot *snapshot)
{
    if (!snapshot) {
        return;
    }
    g_free(snapshot->modules);
    g_free(snapshot);
}

static void reclaim_host_module_snapshots(void)
{
    if (atomic_load_explicit(&host_module_readers,
                             memory_order_seq_cst)) {
        return;
    }
    LatAotV2HostModuleSnapshot *snapshot = host_modules_retired;
    host_modules_retired = NULL;
    atomic_store_explicit(&host_modules_retired_count, 0,
                          memory_order_release);
    while (snapshot) {
        LatAotV2HostModuleSnapshot *next = snapshot->retired_next;
        free_host_module_snapshot(snapshot);
        snapshot = next;
    }
}

static int register_host_module(LatAotV2RuntimeModule *module)
{
    LatAotV2HostModuleSnapshot *old = atomic_load_explicit(
        &host_modules_current, memory_order_acquire);
    size_t old_count = old ? old->count : 0;
    LatAotV2HostModuleSnapshot *replacement = g_new0(
        LatAotV2HostModuleSnapshot, 1);
    if (!replacement) {
        errno = ENOMEM;
        return -1;
    }
    replacement->modules = g_new0(LatAotV2RuntimeModule *, old_count + 1);
    if (!replacement->modules) {
        g_free(replacement);
        errno = ENOMEM;
        return -1;
    }
    replacement->count = old_count + 1;
    if (old_count) {
        memcpy(replacement->modules, old->modules,
               old_count * sizeof(*replacement->modules));
    }
    replacement->modules[old_count] = module;
    qsort(replacement->modules, replacement->count,
          sizeof(*replacement->modules), compare_host_module);
    for (size_t i = 1; i < replacement->count; i++) {
        const LatAotModuleV2 *previous =
            replacement->modules[i - 1]->loaded.descriptor;
        const LatAotModuleV2 *current =
            replacement->modules[i]->loaded.descriptor;
        if ((uintptr_t)previous->text_end >
            (uintptr_t)current->text_begin) {
            g_free(replacement->modules);
            g_free(replacement);
            errno = EEXIST;
            return -1;
        }
    }
    old = atomic_exchange_explicit(&host_modules_current, replacement,
                                   memory_order_seq_cst);
    if (old) {
        old->retired_next = host_modules_retired;
        host_modules_retired = old;
        atomic_fetch_add_explicit(&host_modules_retired_count, 1,
                                  memory_order_release);
    }
    reclaim_host_module_snapshots();
    return 0;
}

static LatAotV2RuntimeModule *find_host_module(uintptr_t host_pc)
{
    atomic_fetch_add_explicit(&host_module_readers, 1,
                              memory_order_seq_cst);
    LatAotV2HostModuleSnapshot *snapshot = atomic_load_explicit(
        &host_modules_current, memory_order_seq_cst);
    size_t left = 0;
    size_t right = snapshot ? snapshot->count : 0;
    while (left < right) {
        size_t middle = left + (right - left) / 2;
        const LatAotModuleV2 *module =
            snapshot->modules[middle]->loaded.descriptor;
        if ((uintptr_t)module->text_begin <= host_pc) {
            left = middle + 1;
        } else {
            right = middle;
        }
    }
    if (!left) {
        atomic_fetch_sub_explicit(&host_module_readers, 1,
                                  memory_order_seq_cst);
        return NULL;
    }
    LatAotV2RuntimeModule *module = snapshot->modules[left - 1];
    if (host_pc >= (uintptr_t)module->loaded.descriptor->text_end) {
        module = NULL;
    }
    atomic_fetch_sub_explicit(&host_module_readers, 1,
                              memory_order_seq_cst);
    return module;
}

#include "latc-aot-v2-report.inc.c"

void latc_aot_v2_flush_pending_keys(void)
{
    submit_runtime_tbsets();
}

void latc_aot_v2_flush_deferred_pending(void)
{
    if (!atomic_load_explicit(&deferred_pending_keys, memory_order_acquire)) {
        return;
    }
    if (submit_runtime_tbsets()) {
        atomic_store_explicit(&deferred_pending_keys, false,
                              memory_order_release);
        atomic_store_explicit(&deferred_flush_failures, 0,
                              memory_order_relaxed);
        return;
    }
    /*
     * The daemon may be temporarily unavailable; retry at later guest
     * syscall boundaries, but stop after a bounded number of attempts so a
     * broken socket cannot add a connect attempt to every syscall forever.
     * The deferred worker still owns the set from the next clone/unshare
     * safe point.
     */
    if (atomic_fetch_add_explicit(&deferred_flush_failures, 1,
                                  memory_order_relaxed) + 1 >= 1000) {
        atomic_store_explicit(&deferred_pending_keys, false,
                              memory_order_release);
    }
}

static int relocate_source_fd(int *owned_fd, int guest_fd)
{
    if (*owned_fd != guest_fd) {
        return 0;
    }
    int replacement = fcntl(guest_fd, F_DUPFD_CLOEXEC, 3);
    if (replacement < 0) {
        return -1;
    }
    *owned_fd = replacement;
    return 0;
}

int latc_aot_v2_relocate_source_fd(int fd)
{
    int result = 0;
    int saved_errno;
    bool submission_locked = false;
    bool journal_locked = false;

    if (fd < 0) {
        return 0;
    }
retry:
    pthread_mutex_lock(&elf_tracker_lock);
    if (key_journal_enabled) {
        if (pthread_mutex_trylock(&submission_lock)) {
            pthread_mutex_unlock(&elf_tracker_lock);
            pthread_mutex_lock(&submission_lock);
            pthread_mutex_unlock(&submission_lock);
            goto retry;
        }
        submission_locked = true;
        pthread_mutex_lock(&key_journal_lock);
        journal_locked = true;
        if (relocate_source_fd(&key_journal_config_fd, fd)) {
            result = -1;
            goto out;
        }
    }
    if (submission_channel == fd) {
        if (!submission_locked && pthread_mutex_trylock(&submission_lock)) {
            pthread_mutex_unlock(&elf_tracker_lock);
            pthread_mutex_lock(&submission_lock);
            pthread_mutex_unlock(&submission_lock);
            goto retry;
        }
        submission_locked = true;
        if (submission_channel == fd) {
            int replacement = fd;
            if (relocate_source_fd(&replacement, fd)) {
                result = -1;
                goto out;
            }
            submission_channel = replacement;
        }
    }
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats; stats = stats->next) {
        if (stats->source_fd != fd) {
            continue;
        }
        if (!submission_locked) {
            /*
             * Never hold the tracker lock while waiting for submission I/O.
             * Recheck ownership after waiting, preserving fork's lock order.
             */
            if (pthread_mutex_trylock(&submission_lock)) {
                pthread_mutex_unlock(&elf_tracker_lock);
                pthread_mutex_lock(&submission_lock);
                pthread_mutex_unlock(&submission_lock);
                goto retry;
            }
            submission_locked = true;
        }
        if (relocate_source_fd(&stats->source_fd, fd)) {
            result = -1;
            goto out;
        }
    }
    for (LatAotV2PendingMapping *pending = pending_mapping_head; pending;
         pending = pending->next) {
        if (relocate_source_fd(&pending->fd, fd)) {
            result = -1;
            goto out;
        }
    }
    for (LatAotV2SourceMapping *source = source_mappings; source;
         source = source->next) {
        if (relocate_source_fd(&source->fd, fd)) {
            result = -1;
            goto out;
        }
    }
out:
    saved_errno = errno;
    if (journal_locked) pthread_mutex_unlock(&key_journal_lock);
    if (submission_locked) {
        pthread_mutex_unlock(&submission_lock);
    }
    pthread_mutex_unlock(&elf_tracker_lock);
    errno = saved_errno;
    return result;
}

static guint tbset_entry_hash(gconstpointer value)
{
    const LatAotV2TbsetEntry *entry = value;
    uint64_t mixed = entry->rva ^ ((uint64_t)entry->flags << 32);
    return (guint)(mixed ^ (mixed >> 32));
}

static gboolean tbset_entry_equal(gconstpointer left, gconstpointer right)
{
    const LatAotV2TbsetEntry *a = left;
    const LatAotV2TbsetEntry *b = right;
    return a->rva == b->rva && a->flags == b->flags;
}

static LatAotV2ModuleStats *add_module_stats(
    const LatGuestElfInfoV2 *info, LatAotV2ModuleState state, int source_fd)
{
    uint64_t begin = info->initial_exec_reservation ?
                     info->exact_exec_ranges[0].begin : info->guest_begin;
    uint64_t end = info->initial_exec_reservation ?
                   info->exact_exec_ranges[0].end : info->guest_end;
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        if (!memcmp(stats->source_sha256, info->source_sha256,
                    sizeof(stats->source_sha256))) {
            if (key_journal_enabled &&
                atomic_load(&stats->source_base) != info->load_bias + info->preferred_base) {
                atomic_store(&key_discovery_failed, true);
            }
            stats->reservation_origin = info->initial_exec_reservation;
            atomic_store_explicit(&stats->guest_begin, begin,
                                  memory_order_release);
            atomic_store_explicit(&stats->guest_end, end,
                                  memory_order_release);
            atomic_store_explicit(&stats->source_base,
                                  info->load_bias + info->preferred_base,
                                  memory_order_release);
            atomic_store_explicit(&stats->state, state,
                                  memory_order_release);
            if (stats->source_fd < 0 && source_fd >= 0) {
                stats->source_fd = fcntl(source_fd, F_DUPFD_CLOEXEC, 3);
            }
            return stats;
        }
    }
    LatAotV2ModuleStats *stats = g_new0(LatAotV2ModuleStats, 1);
    if (!stats) {
        return NULL;
    }
    stats->source_fd = source_fd >= 0 ?
        fcntl(source_fd, F_DUPFD_CLOEXEC, 3) : -1;
    stats->reservation_origin = info->initial_exec_reservation;
    stats->key_exec_range_count = info->exec_range_count;
    for (unsigned i = 0; i < info->exec_range_count; i++) {
        stats->key_exec_ranges[i].begin = info->exact_exec_ranges[i].begin -
            info->load_bias - info->preferred_base;
        stats->key_exec_ranges[i].end = info->exact_exec_ranges[i].end -
            info->load_bias - info->preferred_base;
    }
    if (!key_bitmap_enabled) {
        stats->committed_tbset = g_hash_table_new_full(tbset_entry_hash,
                                                      tbset_entry_equal, g_free, NULL);
        stats->jit_tbset = g_hash_table_new_full(tbset_entry_hash,
                                                tbset_entry_equal, g_free, NULL);
        stats->pending_tbset = g_hash_table_new_full(tbset_entry_hash,
                                                    tbset_entry_equal, g_free, NULL);
    }
    memcpy(stats->source_sha256, info->source_sha256,
           sizeof(stats->source_sha256));
    atomic_store_explicit(&stats->guest_begin, begin,
                          memory_order_relaxed);
    atomic_store_explicit(&stats->guest_end, end,
                          memory_order_relaxed);
    atomic_store_explicit(&stats->source_base,
                          info->load_bias + info->preferred_base,
                          memory_order_relaxed);
    atomic_store_explicit(&stats->state, state, memory_order_relaxed);
    stats->next = atomic_load_explicit(&module_stats, memory_order_relaxed);
    atomic_store_explicit(&module_stats, stats, memory_order_release);
    atomic_fetch_add_explicit(&module_stats_count, 1,
                              memory_order_release);
    return stats;
}

static LatAotV2ModuleStats *module_stats_for_pc(uint64_t guest_pc)
{
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        uint64_t begin = atomic_load_explicit(&stats->guest_begin,
                                              memory_order_acquire);
        uint64_t end = atomic_load_explicit(&stats->guest_end,
                                            memory_order_acquire);
        if (guest_pc >= begin && guest_pc < end) {
            return stats;
        }
    }
    return NULL;
}

static bool elf_source_for_pc(uint64_t pc, uint8_t digest[32], uint64_t *rva)
{
    bool found = false;

    pthread_mutex_lock(&elf_tracker_lock);
    for (guint i = 0; elf_provenance && i < elf_provenance->len; i++) {
        const LatAotV2ElfProvenance *source =
            &g_array_index(elf_provenance, LatAotV2ElfProvenance, i);
        if (pc < source->range.begin || pc >= source->range.end) {
            continue;
        }
        if (found && (*rva != pc - source->base ||
                      memcmp(digest, source->sha256, 32))) {
            found = false;
            break;
        }
        memcpy(digest, source->sha256, 32);
        *rva = pc - source->base;
        found = true;
    }
    pthread_mutex_unlock(&elf_tracker_lock);
    return found;
}

bool latc_aot_v2_is_file_pc(target_ulong guest_pc)
{
    return module_stats_for_pc(guest_pc) != NULL;
}

void latc_aot_v2_trace_jit_generated(target_ulong guest_pc, uint32_t cflags,
                                   uint32_t guest_size)
{
    if (!cached_trace_jit_generated) {
        return;
    }

    uint8_t elf_digest[32];
    const char *kind = "unclassified";
    char source[65] = "-";
    uint64_t rva = 0;
    uint64_t elf_rva;
    int page_flags = page_get_flags(guest_pc);

    if ((page_flags & PAGE_EXEC) &&
               elf_source_for_pc(guest_pc, elf_digest, &elf_rva)) {
        kind = "elf";
        digest_hex(elf_digest, source);
        rva = elf_rva;
    } else if ((page_flags & (PAGE_EXEC | PAGE_ANON)) == (PAGE_EXEC | PAGE_ANON)) {
        kind = "anonymous";
    }

    /* One write keeps records intact in the shared process log. */
    char line[256];
    int len = snprintf(line, sizeof(line),
                       "latx: AOT v2 JIT generated pid=%d pc=0x%llx "
                       "flags=0x%x kind=%s source=%s rva=0x%llx guest_size=%u\n",
                       getpid(), (unsigned long long)guest_pc,
                       (thread_cpu && !(((CPUX86State *)thread_cpu->env_ptr)->hflags &
                           HF_CS64_MASK)) ? LAT_AOT_TB_PARALLEL :
                           aot_v2_semantic_flags(cflags), kind, source,
                       (unsigned long long)rva, guest_size);
    assert(len > 0 && len < sizeof(line));
    ssize_t written = write(STDERR_FILENO, line, len);
    (void)written;
}

void latc_aot_v2_key_scope_enter(CPUState *cpu, uint32_t cflags, bool atomic_step)
{
    target_ulong cs_base;
    uint32_t flags;
    cpu_get_tb_cpu_state(cpu->env_ptr, &key_retry.outer_pc, &cs_base, &flags);
    key_retry.cpu = cpu;
    key_retry.outer_cflags = cflags;
    key_retry.atomic_step = atomic_step;
    key_retry.scope_active = true;
}

void latc_aot_v2_key_scope_leave(void)
{
    key_retry.scope_active = false;
    latc_aot_v2_drop_idle_reader();
}

bool latc_aot_v2_key_retry_pending(void)
{
    return key_retry.pending;
}

bool latc_aot_v2_key_resume_jrra(target_ulong pc, uint32_t cflags)
{
    bool resume = key_retry.resume_jrra && pc == key_retry.resume_pc &&
        cflags == key_retry.resume_cflags;
    if (resume) key_retry.resume_jrra = false;
    return resume;
}

static bool key_in_exact_ranges(const LatAotV2ModuleStats *stats, uint64_t rva)
{
    for (unsigned i = 0; i < stats->key_exec_range_count; i++) {
        if (rva >= stats->key_exec_ranges[i].begin &&
            rva < stats->key_exec_ranges[i].end) return true;
    }
    return false;
}

static LatAotV2ModuleStats *bitmap_candidate(uint64_t pc,
                                             uint32_t cflags, LatTbKey *key)
{
    if (cflags & CF_INVALID) return NULL;
    LatAotV2ModuleStats *stats = module_stats_for_pc(pc);
    if (!stats) return NULL;
    uint64_t base = atomic_load(&stats->source_base);
    if (pc < base || !key_in_exact_ranges(stats, pc - base)) return NULL;
    *key = (LatTbKey){ .guest_rva = pc - base,
        .flags = aot_v2_semantic_flags(cflags) };
    return stats;
}

static void commit_bitmap_key(const LatKeyBitmap *bitmap, const LatTbKey *key)
{
    int result = lat_key_bitmap_commit(bitmap, key);
    if (result < 0) {
        fprintf(stderr, "latx: invalid local journal key at RVA 0x%llx\n",
                (unsigned long long)key->guest_rva);
        _exit(125);
    }
    if (result) atomic_fetch_add_explicit(&bitmap_commits, 1, memory_order_relaxed);
}

void latc_aot_v2_key_gate(CPUState *cpu, target_ulong pc, uint32_t cflags)
{
    if (!key_journal_enabled && !key_bitmap_enabled) return;
    if (key_journal_enabled && atomic_load_explicit(&key_discovery_failed, memory_order_acquire)) {
        fprintf(stderr, "latx: journal gate cannot classify a failed file discovery\n");
        _exit(125);
    }
    bool discovery = atomic_load_explicit(&pending_key_discovery, memory_order_acquire);
    if (key_bitmap_enabled) {
        LatTbKey key;
        LatAotV2ModuleStats *stats = bitmap_candidate(pc, cflags, &key);
        LatKeyBitmap *bitmap = stats ? atomic_load_explicit(&stats->key_bitmap,
                                             memory_order_acquire) : NULL;
        if (bitmap) {
            commit_bitmap_key(bitmap, &key);
            return;
        }
        if (!stats && !discovery) return;
        goto retry;
    }
    LatAotV2ModuleStats *stats = module_stats_for_pc(pc);
    bool committed = false;
    if (stats && pc >= atomic_load(&stats->source_base)) {
        LatAotV2TbsetEntry candidate = {
            .rva = pc - atomic_load(&stats->source_base),
            .flags = aot_v2_semantic_flags(cflags),
        };
        pthread_mutex_lock(&tbset_lock);
        committed = g_hash_table_contains(stats->committed_tbset, &candidate);
        pthread_mutex_unlock(&tbset_lock);
    }
    if (!discovery && (!stats || committed)) return;
retry:
    if (!key_retry.scope_active || key_retry.cpu != cpu || key_retry.pending) {
        fprintf(stderr, "latx: journal gate requires a runtime retry scope pc=0x%llx\n",
                (unsigned long long)pc);
        _exit(125);
    }
    key_retry.pc = pc;
    key_retry.cflags = cflags;
    key_retry.pending = true;
    cpu->exception_index = LATC_AOT_V2_KEY_RETRY;
    mmap_unlock();
    cpu_loop_exit(cpu);
}

void latc_aot_v2_key_publish_check(CPUState *cpu, target_ulong pc, uint32_t cflags)
{
    bool saved = key_retry.scope_active;
    key_retry.scope_active = false;
    /* Direct publication cannot unwind partially built TU/tunnel state. */
    latc_aot_v2_key_gate(cpu, pc, cflags);
    key_retry.scope_active = saved;
}

static void note_dispatch_miss(LatAotV2ModuleStats *stats,
                               uint64_t guest_pc, uint32_t cflags)
{
    /* Count dispatch misses separately from actual JIT TB generation. */
    if (!dispatch_miss_tracking) {
        return;
    }
    stats = module_stats_for_pc(guest_pc);
    int page = page_get_flags(guest_pc);
    if ((page & (PAGE_VALID | PAGE_EXEC)) != (PAGE_VALID | PAGE_EXEC)) {
        atomic_fetch_add(&nonfile_dispatch_misses, 1);
        atomic_fetch_add(&unknown_dispatch_misses, 1);
        return;
    }
    if (page & PAGE_ANON) {
        atomic_fetch_add(&nonfile_dispatch_misses, 1);
        atomic_fetch_add(&anonymous_dispatch_misses, 1);
        return;
    }
    atomic_fetch_add(&file_dispatch_misses, 1);
    if (!stats) {
        atomic_fetch_add(&unattributed_file_dispatch_misses, 1);
        return;
    }
    atomic_fetch_add(&stats->jit_fallbacks, 1);
    uint64_t source_base = atomic_load_explicit(&stats->source_base,
                                                memory_order_acquire);
    uint64_t rva = guest_pc - source_base;
    uint32_t semantic_flags = aot_v2_semantic_flags(cflags);
    uint64_t trace_index = atomic_fetch_add(&traced_dispatch_misses, 1);
    if (trace_index < 1024 && getenv("LATX_AOT_V2_TRACE_MISSES")) {
        char source[65];
        digest_hex(stats->source_sha256, source);
        fprintf(stderr,
                "latx: AOT v2 file miss source=%s rva=0x%llx "
                "flags=0x%x guest_pc=0x%llx\n",
                source, (unsigned long long)rva, semantic_flags,
                (unsigned long long)guest_pc);
    }
}

bool latc_aot_v2_mapping_enabled(void)
{
    /* The accessors already reflect config, environment and CLI precedence. */
    if (option_masked_memory) {
        return false;
    }
    const char *cache = lat_aot_cache_path();
    const char *module = lat_aot_module_path();
    const char *socket = lat_aot_socket_path();
    return (cache && *cache) || (module && *module) || (socket && *socket);
}

static bool trace_jit_key(target_ulong guest_pc)
{
    const char *trace = cached_trace_tb_pc;
    if (trace && *trace) {
        uint64_t target = strtoull(trace, NULL, 0);
        const char *mask_text = cached_trace_tb_mask;
        uint64_t mask = mask_text && *mask_text ?
            strtoull(mask_text, NULL, 0) : UINT64_MAX;
        if (((uint64_t)guest_pc & mask) == (target & mask)) {
            return true;
        }
    }
    return cached_trace_key != NULL;
}

static bool note_jit_key_locked(target_ulong guest_pc, uint32_t cflags,
                                LatAotV2ModuleStats *stats_override)
{
    bool trace = trace_jit_key(guest_pc);
    if (cflags & CF_INVALID) {
        if (trace) {
            fprintf(stderr, "latx: note-key pc=0x%llx pid=%d skip=cf-invalid flags=0x%x\n",
                    (unsigned long long)guest_pc, getpid(), cflags);
        }
        return false;
    }
    LatAotV2ModuleStats *stats = stats_override ?
                                 stats_override : module_stats_for_pc(guest_pc);
    if (!stats || !stats->jit_tbset ||
        g_hash_table_size(stats->jit_tbset) >= LAT_AOT_V2_TBSET_RECORD_LIMIT) {
        if (trace) {
            fprintf(stderr, "latx: note-key pc=0x%llx pid=%d skip=no-stats-or-full stats=%p count=%u\n",
                    (unsigned long long)guest_pc, getpid(), (void *)stats,
                    stats && stats->jit_tbset ?
                    g_hash_table_size(stats->jit_tbset) : 0);
        }
        return false;
    }
    uint64_t source_base = atomic_load_explicit(&stats->source_base,
                                                memory_order_acquire);
    if (guest_pc < source_base) {
        if (trace) {
            fprintf(stderr, "latx: note-key pc=0x%llx pid=%d skip=below-base base=0x%llx\n",
                    (unsigned long long)guest_pc, getpid(),
                    (unsigned long long)source_base);
        }
        return false;
    }
    LatAotV2TbsetEntry candidate = {
        .rva = guest_pc - source_base,
        .flags = aot_v2_semantic_flags(cflags),
    };
    if (g_hash_table_contains(stats->jit_tbset, &candidate)) {
        if (trace) {
            fprintf(stderr, "latx: note-key pc=0x%llx pid=%d skip=duplicate rva=0x%llx\n",
                    (unsigned long long)guest_pc, getpid(),
                    (unsigned long long)candidate.rva);
        }
        return false;
    }
    LatAotV2TbsetEntry *entry = g_new(LatAotV2TbsetEntry, 1);
    if (!entry) {
        return false;
    }
    *entry = candidate;
    g_hash_table_add(stats->jit_tbset, entry);
    LatAotV2TbsetEntry *pending = g_new(LatAotV2TbsetEntry, 1);
    if (!pending) {
        return false;
    }
    *pending = candidate;
    g_hash_table_add(stats->pending_tbset, pending);
    if (trace) {
        fprintf(stderr, "latx: note-key pc=0x%llx pid=%d added rva=0x%llx flags=0x%x jit=%u pending=%u\n",
                (unsigned long long)guest_pc, getpid(),
                (unsigned long long)candidate.rva, candidate.flags,
                g_hash_table_size(stats->jit_tbset),
                g_hash_table_size(stats->pending_tbset));
        fprintf(stderr, "latx: note-key stats=%p source_fd=%d\n",
                (void *)stats, stats->source_fd);
    }
    return true;
}

void latc_aot_v2_note_jit_key(target_ulong guest_pc, uint32_t cflags)
{
    if (key_bitmap_enabled || !latc_aot_v2_mapping_enabled()) {
        return;
    }
    LatAotV2ModuleStats *collect_stats = module_stats_for_pc(guest_pc);
    bool trace = trace_jit_key(guest_pc);
    if (trace) {
        char config_digest[65] = "unavailable";
        char config_bytes[2049] = "";
        if (thread_cpu) {
            LatTranslationConfig config;
            uint8_t digest[32];
            latx_translation_config_capture(thread_cpu->env_ptr, cflags,
                                            &config);
            if (!lat_translation_config_digest(&config, digest, NULL, 0)) {
                digest_hex(digest, config_digest);
            }
            if (getenv("LATC_TRACE_TB_CONFIG")) {
                GBytes *encoded = NULL;
                if (!lat_translation_config_encode(&config, &encoded, NULL, 0)) {
                    gsize size;
                    const uint8_t *data = g_bytes_get_data(encoded, &size);
                    for (gsize i = 0; i < size && i < 1024; i++) {
                        snprintf(config_bytes + i * 2,
                                 sizeof(config_bytes) - i * 2, "%02x",
                                 data[i]);
                    }
                    g_bytes_unref(encoded);
                }
            }
        }
        fprintf(stderr,
                "latx: note-key pc=0x%llx pid=%d page_flags=0x%x "
                "lookup=miss cflags=0x%x "
                "semantic=0x%x config=%s config_bytes=%s\n",
                (unsigned long long)guest_pc, getpid(),
                page_get_flags(guest_pc), cflags, aot_v2_semantic_flags(cflags),
                config_digest, config_bytes);
    }
    const char *socket = lat_aot_socket_path();
    if (trace) {
        fprintf(stderr, "latx: note-key pc=0x%llx pid=%d socket=%s deferred=%d mapping=%d\n",
                (unsigned long long)guest_pc, getpid(),
                socket && *socket ? socket : "-",
                rcu_atfork_child_is_deferred(),
                latc_aot_v2_mapping_enabled());
    }
    if (!socket || !*socket) {
        return;
    }
    pthread_mutex_lock(&tbset_lock);
    bool added = note_jit_key_locked(guest_pc, cflags, collect_stats);
    pthread_mutex_unlock(&tbset_lock);
    if (added) {
        if (rcu_atfork_child_is_deferred()) {
            atomic_store_explicit(&deferred_pending_keys, true,
                                  memory_order_release);
        }
        schedule_runtime_tbset_submission();
        if (trace) {
            fprintf(stderr, "latx: note-key pc=0x%llx pid=%d scheduled deferred=%d\n",
                    (unsigned long long)guest_pc, getpid(),
                    rcu_atfork_child_is_deferred());
        }
    }
}

static int tbset_entry_compare(gconstpointer left, gconstpointer right)
{
    const LatAotV2TbsetEntry *a = left;
    const LatAotV2TbsetEntry *b = right;
    if (a->rva != b->rva) return a->rva < b->rva ? -1 : 1;
    if (a->flags != b->flags) return a->flags < b->flags ? -1 : 1;
    return 0;
}

static bool submit_runtime_tbsets(void)
{
    if (key_bitmap_enabled || !effective_config_ready) return true;
    const char *socket = lat_aot_socket_path();
    if (!socket || !*socket) return true;
    pthread_mutex_lock(&submission_lock);
    bool pending = false;
    pthread_mutex_lock(&tbset_lock);
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats; stats = stats->next) {
        if (stats->source_fd >= 0 && stats->pending_tbset &&
            g_hash_table_size(stats->pending_tbset)) {
            pending = true;
            break;
        }
    }
    pthread_mutex_unlock(&tbset_lock);
    if (!pending) {
        pthread_mutex_unlock(&submission_lock);
        return true;
    }
    uint64_t submission_session = 0;
    if (atomic_load_explicit(&session_active, memory_order_acquire)) {
        if (!session_ensure_attached()) {
            atomic_fetch_add(&compiler_submission_failures, 1);
            pthread_mutex_unlock(&submission_lock);
            return false;
        }
        pthread_mutex_lock(&session_state_lock);
        submission_session = session_id;
        pthread_mutex_unlock(&session_state_lock);
    }
    if (submission_channel < 0 && !lat_aot_ensure_daemon()) {
        atomic_fetch_add(&compiler_submission_failures, 1);
        pthread_mutex_unlock(&submission_lock);
        return false;
    }
    char config_error[128];
    int config_fd = sealed_config_fd("latc-effective-config", effective_config,
                                     config_error, sizeof(config_error));
    if (config_fd < 0) {
        atomic_fetch_add(&compiler_submission_failures, 1);
        if (getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr, "latx: %s\n", config_error);
        }
        pthread_mutex_unlock(&submission_lock);
        return false;
    }
    bool submitted = true;
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        pthread_mutex_lock(&tbset_lock);
        guint count = stats->pending_tbset ?
                      g_hash_table_size(stats->pending_tbset) : 0;
        GArray *entries = count ? g_array_sized_new(
            FALSE, FALSE, sizeof(LatAotV2TbsetEntry), count) : NULL;
        if (entries) {
            GHashTableIter iterator;
            gpointer key;
            g_hash_table_iter_init(&iterator, stats->pending_tbset);
            while (g_hash_table_iter_next(&iterator, &key, NULL)) {
                g_array_append_val(entries, *(LatAotV2TbsetEntry *)key);
            }
        }
        pthread_mutex_unlock(&tbset_lock);
        if (!entries || stats->source_fd < 0) {
            if (entries && getenv("LATX_AOT_V2_REPORT")) {
                char skip_source[65];
                digest_hex(stats->source_sha256, skip_source);
                fprintf(stderr, "latx: AOT v2 pending TB set not submitted source=%s count=%u source_fd=%d\n",
                        skip_source, count, stats->source_fd);
            }
            if (entries) g_array_free(entries, TRUE);
            continue;
        }
        g_array_sort(entries, tbset_entry_compare);
        char source[65];
        digest_hex(stats->source_sha256, source);
        const char *trace_pc = getenv("LATC_TRACE_TB_PC");
        if (trace_pc && *trace_pc) {
            uint64_t target_pc = strtoull(trace_pc, NULL, 0);
            uint64_t source_base = atomic_load_explicit(
                &stats->source_base, memory_order_acquire);
            uint64_t target_rva = target_pc >= source_base ?
                                  target_pc - source_base : UINT64_MAX;
            bool contains_target = false;
            for (guint i = 0; i < entries->len; i++) {
                const LatAotV2TbsetEntry *entry = &g_array_index(
                    entries, LatAotV2TbsetEntry, i);
                contains_target |= entry->rva == target_rva;
            }
            fprintf(stderr,
                    "latx: AOT v2 submission candidate pid=%d stats=%p source=%s source_fd=%d "
                    "keys=%u target_rva=0x%llx contains_target=%d\n",
                    getpid(), (void *)stats, source, stats->source_fd, count,
                    (unsigned long long)target_rva, contains_target);
        }
        char error[256] = {0};
        int output_fd = memfd_create("latc-tbset",
                                     MFD_CLOEXEC | MFD_ALLOW_SEALING);
        LatTbKeySet key_set = { .count = entries->len };
        memcpy(key_set.source_sha256, stats->source_sha256, 32);
        key_set.keys = g_new0(LatTbKey, key_set.count);
        for (guint i = 0; i < entries->len; i++) {
            const LatAotV2TbsetEntry *entry = &g_array_index(
                entries, LatAotV2TbsetEntry, i);
            key_set.keys[i].guest_rva = entry->rva;
            key_set.keys[i].flags = entry->flags;
        }
        int failed = output_fd < 0 || !key_set.keys;
        if (!failed && lat_tb_key_set_write_fd(
                            output_fd, &key_set, error, sizeof(error))) {
            failed = 1;
        }
        if (!failed && fsync(output_fd)) {
            failed = 1;
        }
        if (!failed && fcntl(output_fd, F_ADD_SEALS,
                             F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW |
                             F_SEAL_SEAL)) {
            snprintf(error, sizeof(error), "cannot seal TB set descriptor: %s",
                     strerror(errno));
            failed = 1;
        }
        if (failed && output_fd >= 0) {
            close(output_fd);
        }
        g_free(key_set.keys);
        int tbset_fd = failed ? -1 : output_fd;
        uint64_t request_id;
        if (!next_compiler_request_id(&request_id)) {
            if (tbset_fd >= 0) close(tbset_fd);
            g_array_free(entries, TRUE);
            continue;
        }
        int submit_result = -1;
        if (tbset_fd >= 0) {
            if (submission_channel >= 0) {
                submit_result = submission_session ?
                    latcd_client_channel_submit_session_keys_fd(
                        submission_channel, submission_session,
                        stats->source_fd, tbset_fd, config_fd,
                        LATCD_PRIORITY_LIBRARY, request_id,
                        error, sizeof(error)) :
                    latcd_client_channel_submit_keys_fd(
                        submission_channel, stats->source_fd, tbset_fd,
                        config_fd, LATCD_PRIORITY_LIBRARY, request_id,
                        request_id, error, sizeof(error));
            } else {
                submit_result = submission_session ?
                    latcd_client_submit_session_keys_fd(
                        socket, submission_session, stats->source_fd,
                        tbset_fd, config_fd, LATCD_PRIORITY_LIBRARY,
                        request_id, error, sizeof(error)) :
                    latcd_client_submit_keys_fd(
                        socket, stats->source_fd, tbset_fd, config_fd,
                        LATCD_PRIORITY_LIBRARY, request_id, request_id,
                        error, sizeof(error));
            }
            if (submission_channel >= 0 && submit_result &&
                (errno == EPIPE || errno == ECONNRESET)) {
                int saved = errno;
                close(submission_channel);
                submission_channel = -1;
                errno = saved;
            }
        }
        if (submit_result) {
            atomic_fetch_add(&compiler_submission_failures, 1);
            submitted = false;
            if (getenv("LATX_AOT_V2_REPORT")) {
                fprintf(stderr,
                        "latx: AOT v2 TB set submission failed source=%s "
                        "failed=%d output_fd=%d tbset_fd=%d errno=%s "
                        "error=%s\n",
                        source, failed, output_fd, tbset_fd, strerror(errno),
                        error[0] ? error : "none");
            }
        } else {
            atomic_fetch_add(&compiler_submissions, 1);
            pthread_mutex_lock(&tbset_lock);
            for (guint i = 0; i < entries->len; i++) {
                g_hash_table_remove(stats->pending_tbset, &g_array_index(
                    entries, LatAotV2TbsetEntry, i));
            }
            pthread_mutex_unlock(&tbset_lock);
            if (getenv("LATX_AOT_V2_REPORT")) {
                fprintf(stderr,
                        "latx: AOT v2 TB set submitted source=%s keys=%u\n",
                        source, count);
            }
        }
        if (tbset_fd >= 0) close(tbset_fd);
        g_array_free(entries, TRUE);
    }
    if (config_fd >= 0) close(config_fd);
    pthread_mutex_unlock(&submission_lock);
    return submitted;
}

#ifdef CONFIG_LOONGARCH_NEW_WORLD
static void *runtime_tbset_submission_thread(void *opaque)
{
    (void)opaque;
    uint64_t handled = 0;
    int heartbeat_interval_us = session_heartbeat_interval_us();
    pthread_mutex_lock(&submission_control_lock);
    struct timespec heartbeat_deadline;
    clock_gettime(CLOCK_REALTIME, &heartbeat_deadline);
    uint64_t next_heartbeat_deadline_us =
        (uint64_t)heartbeat_deadline.tv_sec * 1000000 +
        (uint64_t)heartbeat_deadline.tv_nsec / 1000 + heartbeat_interval_us;
    heartbeat_deadline.tv_sec = next_heartbeat_deadline_us / 1000000;
    heartbeat_deadline.tv_nsec =
        (long)(next_heartbeat_deadline_us % 1000000) * 1000;
    for (;;) {
        while (submission_generation == handled) {
            int wait_error = pthread_cond_timedwait(
                &submission_control_cond, &submission_control_lock,
                &heartbeat_deadline);
            if (wait_error == ETIMEDOUT) {
                if (session_heartbeat_deferred() &&
                    atomic_load_explicit(&session_active,
                                         memory_order_acquire)) {
                    pthread_mutex_unlock(&submission_control_lock);
                    session_refresh_once();
                    pthread_mutex_lock(&submission_control_lock);
                }
                clock_gettime(CLOCK_REALTIME, &heartbeat_deadline);
                next_heartbeat_deadline_us =
                    (uint64_t)heartbeat_deadline.tv_sec * 1000000 +
                    (uint64_t)heartbeat_deadline.tv_nsec / 1000 +
                    heartbeat_interval_us;
                heartbeat_deadline.tv_sec =
                    next_heartbeat_deadline_us / 1000000;
                heartbeat_deadline.tv_nsec =
                    (long)(next_heartbeat_deadline_us % 1000000) * 1000;
            }
        }
        uint64_t target = submission_generation;
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        long debounce_ns = 100 * 1000 * 1000;
        deadline.tv_nsec += debounce_ns;
        if (deadline.tv_nsec >= 1000 * 1000 * 1000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000 * 1000 * 1000;
        }
        while (pthread_cond_timedwait(&submission_control_cond,
                                      &submission_control_lock,
                                      &deadline) != ETIMEDOUT) {
            target = submission_generation;
        }
        pthread_mutex_unlock(&submission_control_lock);
        bool submitted = submit_runtime_tbsets();
        handled = target;
        pthread_mutex_lock(&submission_control_lock);
        if (!submitted && submission_generation == handled) {
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += 5;
            pthread_cond_timedwait(&submission_control_cond,
                                  &submission_control_lock, &deadline);
            handled--;
        }
    }
    return NULL;
}
#endif

static void schedule_runtime_tbset_submission(void)
{
    if (key_bitmap_enabled) return;
#ifndef CONFIG_LOONGARCH_NEW_WORLD
    /* Guest fork uses raw clone on the old-world ABI. Keep libc-owning
     * submission work on the guest thread so fork children cannot inherit a
     * lock owned by a vanished host-only pthread. Existing exec/exit flush
     * points submit the deferred set synchronously. */
    return;
#else
    pthread_mutex_lock(&submission_control_lock);
    submission_generation++;
    if (!submission_thread_started && !rcu_atfork_child_is_deferred()) {
        pthread_t thread;
        sigset_t set, oldset;
        /* This host-only worker has no thread_cpu for guest signal delivery. */
        sigfillset(&set);
        sigdelset(&set, SIGSEGV);
        sigdelset(&set, SIGFPE);
        sigdelset(&set, SIGILL);
        int err = pthread_sigmask(SIG_SETMASK, &set, &oldset);
        if (!err) {
            err = pthread_create(&thread, NULL,
                                 runtime_tbset_submission_thread, NULL);
            pthread_sigmask(SIG_SETMASK, &oldset, NULL);
        }
        if (!err) {
            submission_thread_started = true;
            pthread_detach(thread);
        }
    }
    pthread_cond_signal(&submission_control_cond);
    pthread_mutex_unlock(&submission_control_lock);
#endif
}

void latc_aot_v2_start_deferred_submission(void)
{
    if (atomic_load_explicit(&active, memory_order_acquire)) {
        session_start_heartbeat_thread();
        schedule_runtime_tbset_submission();
    }
}

static void record_elf_provenance(LatAotV2SourceMapping *mapping,
                                  const LatGuestElfInfoV2 *info)
{
    LatGuestElfRangeV2 ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];

    if (!cached_trace_jit_generated || mapping->provenance_recorded) {
        return;
    }
    size_t count = lat_guest_elf_project_exec_v2(info, mapping->guest_start,
                                                mapping->mapping_size,
                                                mapping->file_offset, ranges);
    if (!count) {
        return;
    }
    if (!elf_provenance) {
        elf_provenance = g_array_new(FALSE, FALSE, sizeof(LatAotV2ElfProvenance));
    }
    LatAotV2ElfProvenance source = { .base = info->load_bias + info->preferred_base };
    memcpy(source.sha256, info->source_sha256, sizeof(source.sha256));
    for (size_t i = 0; i < count; i++) {
        source.range = ranges[i];
        g_array_append_val(elf_provenance, source);
    }
    mapping->provenance_recorded = true;
}

/* Called with elf_tracker_lock held. Readers can use the global counter
 * until the module statistics and the live instance count are both ready.
 */
static void attach_instance_stats(LatAotV2RuntimeInstance *runtime,
                                  LatAotV2ModuleStats *stats)
{
    atomic_fetch_add_explicit(&stats->live_instances, 1, memory_order_release);
    atomic_store_explicit(&runtime->stats, stats, memory_order_release);
}

static void drain_mappings(void)
{
    if (have_mmap_lock()) {
        return;
    }
    bool lock_mappings = false;
    for (;;) {
        if (lock_mappings) {
            mmap_lock();
        }
        pthread_mutex_lock(&elf_tracker_lock);
        LatAotV2PendingMapping *pending = pending_mapping_head;
        if (!pending) {
            atomic_store_explicit(&pending_key_discovery, false, memory_order_release);
            pthread_mutex_unlock(&elf_tracker_lock);
            if (lock_mappings) {
                mmap_unlock();
            }
            break;
        }
        if (!elf_tracker) {
            lat_guest_elf_set_cache_directory_v2(lat_aot_cache_path());
            elf_tracker = lat_guest_elf_tracker_new_v2();
        }
        const LatGuestElfInfoV2 *info = NULL;
        int added = 0;
        char error[256] = {0};
        int result = !elf_tracker || lat_guest_elf_tracker_note_v2(
            elf_tracker, pending->fd, pending->guest_start,
            pending->mapping_size, pending->file_offset, TARGET_PAGE_SIZE,
            verify_discovered_exec_mapping, pending,
            &info, &added, error, sizeof(error));
        if (result && elf_tracker && errno == EAGAIN && !lock_mappings) {
            /* Invalidation takes mmap_lock before elf_tracker_lock. */
            pthread_mutex_unlock(&elf_tracker_lock);
            lock_mappings = true;
            continue;
        }
        pending_mapping_head = pending->next;
        if (!pending_mapping_head) {
            pending_mapping_tail = &pending_mapping_head;
        }
        if (!result && cached_trace_jit_generated && pending->mapping_id) {
            for (LatAotV2SourceMapping *source = source_mappings; source;
                 source = source->next) {
                if (source->mapping_id == pending->mapping_id) {
                    record_elf_provenance(source, info);
                    break;
                }
            }
        }
        if (!result && added) {
            discovered_elfs++;
            LatAotV2RuntimeInstance *instance = NULL;
            int64_t registration_start = g_get_monotonic_time();
            int registered = register_discovered_module(
                info, &instance, error, sizeof(error));
            uint64_t registration_ns =
                (g_get_monotonic_time() - registration_start) * 1000;
            LatAotV2ModuleStats *stats = add_module_stats(
                info, registered > 0 ? LAT_AOT_V2_MODULE_REGISTERED :
                registered == 0 ? LAT_AOT_V2_MODULE_MISSING :
                                  LAT_AOT_V2_MODULE_REJECTED,
                pending->fd);
            if (stats) {
                atomic_store_explicit(&stats->registration_ns,
                                      registration_ns,
                                      memory_order_release);
                if (!key_bitmap_enabled) {
                    latc_aot_v2_collect_existing_jit_tbs(info->guest_begin,
                                                        info->guest_end);
                }
            }
            if (instance && stats) {
                attach_instance_stats(instance, stats);
            }
            if (getenv("LATX_AOT_V2_REPORT")) {
                fprintf(stderr,
                        "latx: AOT v2 discovered ELF pid=%d dev=%llu ino=%llu "
                        "bias=0x%llx range=0x%llx-0x%llx exec_ranges=%u "
                        "module=%s%s%s\n",
                        getpid(),
                        (unsigned long long)info->device,
                        (unsigned long long)info->inode,
                        (unsigned long long)info->load_bias,
                        (unsigned long long)info->guest_begin,
                        (unsigned long long)info->guest_end,
                        info->exec_range_count,
                        registered > 0 ? "registered" :
                        registered == 0 ? "missing" : "rejected",
                        error[0] ? " reason=" : "",
                        error);
            }
        } else if (result && getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr,
                    "latx: AOT v2 ignored file mapping "
                    "start=0x%llx size=0x%llx offset=0x%llx: %s\n",
                    (unsigned long long)pending->guest_start,
                    (unsigned long long)pending->mapping_size,
                    (unsigned long long)pending->file_offset,
                    error[0] ? error : strerror(errno));
        }
        if (result) atomic_store_explicit(&key_discovery_failed, true, memory_order_release);
        pthread_mutex_unlock(&elf_tracker_lock);
        if (lock_mappings) {
            mmap_unlock();
            lock_mappings = false;
        }
        close(pending->fd);
        free(pending);
    }
}

void latc_aot_v2_drain_mmaps(void)
{
    drain_mappings();
}

static bool read_mapped_guest_bytes(uint64_t addr, void *buffer, size_t len)
{
    if (!guest_range_valid_untagged(addr, len) ||
        !page_check_range(addr, len, PAGE_READ)) {
        return false;
    }
    size_t done = 0;
    while (done < len) {
        uint64_t current = addr + done;
        size_t count = MIN(len - done,
                           TARGET_PAGE_SIZE - (size_t)(current & TARGET_PAGE_MASK));
        char *host = g2h_untagged(current);
        ShadowPageDesc *shadow = page_get_target_data(current);
        if (shadow) {
            host += shadow->access_off;
        }
        struct iovec local = { (char *)buffer + done, count };
        struct iovec remote = { host, count };
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != count) {
            return false;
        }
        done += count;
    }
    return true;
}

void latc_aot_v2_note_mmap(int fd, uint64_t guest_start,
                           uint64_t mapping_size, uint64_t file_offset)
{
    if (!latc_aot_v2_mapping_enabled()) {
        close(fd);
        return;
    }
    LatAotV2PendingMapping *pending = g_new0(LatAotV2PendingMapping, 1);
    if (!pending) {
        close(fd);
        return;
    }
    *pending = (LatAotV2PendingMapping) {
        .fd = fd,
        .guest_start = guest_start,
        .mapping_size = mapping_size,
        .file_offset = file_offset,
    };
    LatAotV2SourceMapping *source = g_new0(LatAotV2SourceMapping, 1);
    if (source) {
        source->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (source->fd < 0) {
            g_free(source);
            source = NULL;
        } else {
            source->guest_start = guest_start;
            source->mapping_size = mapping_size;
            source->file_offset = file_offset;
        }
    }
    pthread_mutex_lock(&elf_tracker_lock);
    if (source) {
        pending->mapping_id = source->mapping_id = ++next_source_mapping_id;
        source->next = source_mappings;
        source_mappings = source;
    }
    *pending_mapping_tail = pending;
    pending_mapping_tail = &pending->next;
    atomic_store_explicit(&pending_key_discovery, true, memory_order_release);
    pthread_mutex_unlock(&elf_tracker_lock);
}

static void remove_elf_provenance(uint64_t begin, uint64_t end)
{
    if (!elf_provenance) {
        return;
    }
    for (guint i = elf_provenance->len; i > 0; i--) {
        LatAotV2ElfProvenance *source =
            &g_array_index(elf_provenance, LatAotV2ElfProvenance, i - 1);
        if (begin >= source->range.end || end <= source->range.begin) {
            continue;
        }
        if (begin > source->range.begin && end < source->range.end) {
            LatAotV2ElfProvenance tail = *source;
            source->range.end = begin;
            tail.range.begin = end;
            g_array_append_val(elf_provenance, tail);
        } else if (begin > source->range.begin) {
            source->range.end = begin;
        } else if (end < source->range.end) {
            source->range.begin = end;
        } else {
            g_array_remove_index_fast(elf_provenance, i - 1);
        }
    }
}

static void remove_source_mappings_locked(uint64_t guest_start,
                                          uint64_t guest_end)
{
    remove_elf_provenance(guest_start, guest_end);
    LatAotV2SourceMapping **link = &source_mappings;
    while (*link) {
        LatAotV2SourceMapping *source = *link;
        uint64_t source_end = source->guest_start + source->mapping_size;
        if (guest_start < source_end && guest_end > source->guest_start) {
            *link = source->next;
            close(source->fd);
            g_free(source);
        } else {
            link = &source->next;
        }
    }
    LatAotV2PendingMapping **pending_link = &pending_mapping_head;
    while (*pending_link) {
        LatAotV2PendingMapping *pending = *pending_link;
        if (guest_start < pending->guest_start + pending->mapping_size &&
            guest_end > pending->guest_start) {
            *pending_link = pending->next;
            close(pending->fd);
            g_free(pending);
        } else {
            pending_link = &pending->next;
        }
    }
    pending_mapping_tail = pending_link;
    if (!pending_mapping_head) {
        atomic_store_explicit(&pending_key_discovery, false, memory_order_release);
    }
}

static uint32_t instance_exec_range_overlap_count(
    const LatAotModuleInstanceV2 *instance, uint64_t guest_start,
    uint64_t guest_end)
{
    if (!instance->exec_range_count) {
        return guest_start < instance->guest_end &&
               guest_end > instance->guest_begin;
    }
    uint32_t overlaps = 0;
    for (uint32_t i = 0; i < instance->exec_range_count; i++) {
        if (guest_start < instance->exec_ranges[i].end &&
            guest_end > instance->exec_ranges[i].begin) {
            overlaps++;
        }
    }
    return overlaps;
}

bool latc_aot_v2_invalidate_range(CPUState *cpu, uint64_t guest_start,
                                  uint64_t mapping_size,
                                  LatcAotV2InvalidationReason reason)
{
    if (!mapping_size || guest_start > UINT64_MAX - mapping_size ||
        reason > LATC_AOT_V2_INVALIDATE_CODE_WRITE) {
        return false;
    }
    uint64_t guest_end = guest_start + mapping_size;
    bool current_invalidated = false;
    pthread_mutex_lock(&elf_tracker_lock);
    if (elf_tracker && reason != LATC_AOT_V2_INVALIDATE_CODE_WRITE &&
        reason != LATC_AOT_V2_INVALIDATE_PROTECTION) {
        lat_guest_elf_tracker_remove_range_v2(elf_tracker, guest_start,
                                              mapping_size);
    }
    if (reason != LATC_AOT_V2_INVALIDATE_CODE_WRITE &&
        reason != LATC_AOT_V2_INVALIDATE_PROTECTION) {
        remove_source_mappings_locked(guest_start, guest_end);
        for (LatAotV2ModuleStats *stats = atomic_load_explicit(
                 &module_stats, memory_order_acquire); stats; stats = stats->next) {
            if (stats->reservation_origin &&
                guest_start < atomic_load_explicit(&stats->guest_end,
                                                    memory_order_relaxed) &&
                guest_end > atomic_load_explicit(&stats->guest_begin,
                                                  memory_order_relaxed)) {
                atomic_store_explicit(&stats->guest_end, 0, memory_order_release);
            }
        }
    }
    size_t deactivated = 0;
    size_t deactivated_exec_ranges = 0;
#ifdef CONFIG_LATX_FAST_JMPCACHE
    bool clear_legacy_fast_cache = false;
#endif
    if (registry_initialized &&
        lat_aot_v2_registry_deactivate_range(&registry, guest_start, guest_end,
                                             &deactivated)) {
        pthread_mutex_unlock(&elf_tracker_lock);
        return false;
    }
    LatAotV2RuntimeInstance **runtime_link = &runtime_instances;
    while (*runtime_link) {
        LatAotV2RuntimeInstance *runtime = *runtime_link;
        LatAotModuleInstanceV2 *instance = &runtime->instance;
        uint32_t overlaps = instance_exec_range_overlap_count(
            instance, guest_start, guest_end);
        uint64_t generation = atomic_load_explicit(
            &instance->generation, memory_order_acquire);
        if (!overlaps ||
            atomic_load_explicit(&instance->active, memory_order_acquire)) {
            runtime_link = &runtime->next;
            continue;
        }
        runtime->handled_invalidation_generation = generation;
        deactivated_exec_ranges += overlaps;
#ifdef CONFIG_LATX_FAST_JMPCACHE
        clear_legacy_fast_cache |= runtime->runtime_module &&
            runtime->runtime_module->legacy_fast_cache;
#endif
        bool was_current = aot_v2_current_instance == instance;
#ifdef CONFIG_LATX_FAST_JMPCACHE
        if (cpu) {
            was_current |= ((CPUArchState *)cpu->env_ptr)
                ->aot_v2_current_context == instance;
        }
#endif
        current_invalidated |= was_current;
        LatAotV2ModuleStats *stats = atomic_load_explicit(
            &runtime->stats, memory_order_acquire);
        if (stats) {
            size_t previous_live = atomic_fetch_sub_explicit(
                &stats->live_instances, 1, memory_order_acq_rel);
            if (previous_live == 1) {
                atomic_store_explicit(&stats->state,
                                      LAT_AOT_V2_MODULE_INACTIVE,
                                      memory_order_release);
            }
        }
        if (aot_v2_current_instance == instance) {
            aot_v2_current_instance = NULL;
            aot_v2_current_generation = 0;
        }
        if (aot_v2_idle_reader() == instance) {
            latc_aot_v2_drop_idle_reader();
        }
#ifdef CONFIG_LATX_FAST_JMPCACHE
        if (cpu && ((CPUArchState *)cpu->env_ptr)
                       ->aot_v2_current_context == instance) {
            latx_aot_v2_fast_jmp_cache_set_context(cpu, NULL);
        }
#endif
        if (getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr,
                    "latx: AOT v2 deactivated range=0x%llx-0x%llx "
                    "generation=%llu reason=%s\n",
                    (unsigned long long)instance->guest_begin,
                    (unsigned long long)instance->guest_end,
                    (unsigned long long)generation,
                    invalidation_reason_name(reason));
        }
        *runtime_link = runtime->next;
        runtime->next = runtime_instances_retired;
        runtime_instances_retired = runtime;
        atomic_fetch_sub_explicit(&runtime_instance_live_count, 1,
                                  memory_order_release);
        atomic_fetch_add_explicit(&runtime_instance_retired_count, 1,
                                  memory_order_release);
    }
    if (deactivated) {
        if (reason == LATC_AOT_V2_INVALIDATE_CODE_WRITE && coverage_open()) {
            coverage_event(LATC_COVERAGE_WRITE, guest_start, mapping_size,
                           deactivated, 0, 0, 0);
        }
        atomic_fetch_add_explicit(&registry_generation, 1,
                                  memory_order_release);
        atomic_fetch_add(&invalidated_instances, deactivated);
        atomic_fetch_add(&invalidated_exec_ranges, deactivated_exec_ranges);
        atomic_fetch_add(&invalidation_reasons[reason], 1);
    }
#ifdef CONFIG_LATX_FAST_JMPCACHE
    if (clear_legacy_fast_cache) {
        CPUState *clear_cpu;
        if (cpu) {
            latx_fast_jmp_cache_clear_all(cpu);
        }
        CPU_FOREACH(clear_cpu) {
            if (clear_cpu != cpu) {
                latx_fast_jmp_cache_clear_all(clear_cpu);
            }
        }
    }
#endif
    recycle_retired_instances_locked();
    pthread_mutex_unlock(&elf_tracker_lock);
    return current_invalidated;
}

void latc_aot_v2_note_munmap(CPUState *cpu, uint64_t guest_start,
                             uint64_t mapping_size)
{
    latc_aot_v2_invalidate_range(cpu, guest_start, mapping_size,
                                 LATC_AOT_V2_INVALIDATE_UNMAP);
}

#if !defined(CONFIG_LATX_KZT)
static uintptr_t latc_aot_v2_identity_guest_pc(uintptr_t guest_pc)
{
    return guest_pc;
}
#endif

static int bind_runtime_targets(void)
{
    LatAotRuntimeTargetsV2 targets = {
        .struct_size = sizeof(targets),
    };
    targets.target[LAT_AOT_TARGET_EPILOGUE_RET_ID_1] =
        context_switch_native_to_bt_ret_id_1;
    targets.target[LAT_AOT_TARGET_EPILOGUE_RET_ID_0] =
        context_switch_native_to_bt_ret_id_0;
    targets.target[LAT_AOT_TARGET_JIRL_EPILOGUE_RET_ID_1] =
        context_switch_native_to_bt_ret_id_1;
    targets.target[LAT_AOT_TARGET_JIRL_EPILOGUE_RET_ID_0] =
        context_switch_native_to_bt_ret_id_0;
    targets.target[LAT_AOT_TARGET_EPILOGUE_RET_0] =
        context_switch_native_to_bt_ret_0;
    targets.target[LAT_AOT_TARGET_UPDATE_MXCSR_STATUS] =
        (uintptr_t)update_mxcsr_status;
    targets.target[LAT_AOT_TARGET_FXSAVE] = (uintptr_t)helper_fxsave;
    targets.target[LAT_AOT_TARGET_FXRSTOR] = (uintptr_t)helper_fxrstor;
    targets.target[LAT_AOT_TARGET_FPREGS_X80_TO_64] =
        (uintptr_t)convert_fpregs_x80_to_64;
    targets.target[LAT_AOT_TARGET_FPREGS_64_TO_X80] =
        (uintptr_t)convert_fpregs_64_to_x80;
    targets.target[LAT_AOT_TARGET_UPDATE_FP_STATUS] =
        (uintptr_t)update_fp_status;
    targets.target[LAT_AOT_TARGET_CPUID] = (uintptr_t)helper_cpuid;
    targets.target[LAT_AOT_TARGET_RAISE_ILLOP] =
        (uintptr_t)helper_raise_illop;
    targets.target[LAT_AOT_TARGET_RAISE_GPF] =
        (uintptr_t)helper_raise_gpf;
    targets.target[LAT_AOT_TARGET_PCMPISTRI_XMM] =
        (uintptr_t)helper_pcmpistri_xmm;
    targets.target[LAT_AOT_TARGET_PCMPISTRM_XMM] =
        (uintptr_t)helper_pcmpistrm_xmm;
    targets.target[LAT_AOT_TARGET_EFLAGTF] = (uintptr_t)helper_eflagtf;
    targets.target[LAT_AOT_TARGET_LOG2] = (uintptr_t)log2;
    targets.target[LAT_AOT_TARGET_POW] = (uintptr_t)pow;
    targets.target[LAT_AOT_TARGET_SIN] = (uintptr_t)sin;
    targets.target[LAT_AOT_TARGET_COS] = (uintptr_t)cos;
    targets.target[LAT_AOT_TARGET_ATAN2] = (uintptr_t)atan2;
    targets.target[LAT_AOT_TARGET_LOGB] = (uintptr_t)logb;
    targets.target[LAT_AOT_TARGET_SINCOS] = (uintptr_t)sincos;
    targets.target[LAT_AOT_TARGET_FPATAN] = (uintptr_t)helper_fpatan;
    targets.target[LAT_AOT_TARGET_FPTAN] = (uintptr_t)helper_fptan;
    targets.target[LAT_AOT_TARGET_FPREM] = (uintptr_t)helper_fprem;
    targets.target[LAT_AOT_TARGET_FPREM1] = (uintptr_t)helper_fprem1;
    targets.target[LAT_AOT_TARGET_FRNDINT] = (uintptr_t)helper_frndint;
    targets.target[LAT_AOT_TARGET_F2XM1] = (uintptr_t)helper_f2xm1;
    targets.target[LAT_AOT_TARGET_FXTRACT] = (uintptr_t)helper_fxtract;
    targets.target[LAT_AOT_TARGET_FYL2X] = (uintptr_t)helper_fyl2x;
    targets.target[LAT_AOT_TARGET_FYL2XP1] = (uintptr_t)helper_fyl2xp1;
    targets.target[LAT_AOT_TARGET_FSINCOS] = (uintptr_t)helper_fsincos;
    targets.target[LAT_AOT_TARGET_FSIN] = (uintptr_t)helper_fsin;
    targets.target[LAT_AOT_TARGET_FCOS] = (uintptr_t)helper_fcos;
    targets.target[LAT_AOT_TARGET_FBLD_ST0] = (uintptr_t)helper_fbld_ST0;
    targets.target[LAT_AOT_TARGET_FBST_ST0] = (uintptr_t)helper_fbst_ST0;
    targets.target[LAT_AOT_TARGET_AESIMC_XMM] =
        (uintptr_t)helper_aesimc_xmm;
    targets.target[LAT_AOT_TARGET_AESKEYGENASSIST_XMM] =
        (uintptr_t)helper_aeskeygenassist_xmm;
    targets.target[LAT_AOT_TARGET_AESDEC_XMM] =
        (uintptr_t)helper_aesdec_xmm;
    targets.target[LAT_AOT_TARGET_AESDECLAST_XMM] =
        (uintptr_t)helper_aesdeclast_xmm;
    targets.target[LAT_AOT_TARGET_AESENC_XMM] =
        (uintptr_t)helper_aesenc_xmm;
    targets.target[LAT_AOT_TARGET_AESENCLAST_XMM] =
        (uintptr_t)helper_aesenclast_xmm;
    targets.target[LAT_AOT_TARGET_SHA1NEXTE] = (uintptr_t)helper_sha1nexte;
    targets.target[LAT_AOT_TARGET_SHA1MSG1] = (uintptr_t)helper_sha1msg1;
    targets.target[LAT_AOT_TARGET_SHA1MSG2] = (uintptr_t)helper_sha1msg2;
    targets.target[LAT_AOT_TARGET_SHA256MSG1] = (uintptr_t)helper_sha256msg1;
    targets.target[LAT_AOT_TARGET_SHA256MSG2] = (uintptr_t)helper_sha256msg2;
    targets.target[LAT_AOT_TARGET_SHA1RNDS4_F0] =
        (uintptr_t)helper_sha1rnds4_f0;
    targets.target[LAT_AOT_TARGET_SHA1RNDS4_F1] =
        (uintptr_t)helper_sha1rnds4_f1;
    targets.target[LAT_AOT_TARGET_SHA1RNDS4_F2] =
        (uintptr_t)helper_sha1rnds4_f2;
    targets.target[LAT_AOT_TARGET_SHA1RNDS4_F3] =
        (uintptr_t)helper_sha1rnds4_f3;
    targets.target[LAT_AOT_TARGET_SHA256RNDS2_XMM0] =
        (uintptr_t)helper_sha256rnds2_xmm0;
    targets.target[LAT_AOT_TARGET_RAISE_INT] = (uintptr_t)helper_raise_int;
    targets.target[LAT_AOT_TARGET_RAISE_TRAPOP] =
        (uintptr_t)helper_raise_trapop;
    targets.target[LAT_AOT_TARGET_RAISE_INTO] = (uintptr_t)helper_raise_into;
    targets.target[LAT_AOT_TARGET_RAISE_BOUND] =
        (uintptr_t)helper_raise_bound;
    targets.target[LAT_AOT_TARGET_XGETBV] = (uintptr_t)helper_xgetbv;
    targets.target[LAT_AOT_TARGET_XSAVE] = (uintptr_t)helper_xsave;
    targets.target[LAT_AOT_TARGET_XSAVEOPT] = (uintptr_t)helper_xsaveopt;
    targets.target[LAT_AOT_TARGET_XRSTOR] = (uintptr_t)helper_xrstor;
    targets.target[LAT_AOT_TARGET_XSETBV] = (uintptr_t)helper_xsetbv;
#if defined(CONFIG_LATX_KZT)
    targets.target[LAT_AOT_TARGET_KZT_GET_ALTERNATE] =
        (uintptr_t)kzt_get_alternate_pc;
#else
    targets.target[LAT_AOT_TARGET_KZT_GET_ALTERNATE] =
        (uintptr_t)latc_aot_v2_identity_guest_pc;
#endif
    if (lat_aot_runtime_bind_pcmpestr((uintptr_t)helper_pcmpestri_xmm,
                                    (uintptr_t)helper_pcmpestrm_xmm)) {
        return -1;
    }
    return lat_aot_runtime_bind_targets(&targets);
}

static void raise_syscall_through_lat(void *opaque)
{
    (void)opaque;
    helper_raise_syscall();
    abort();
}

static void digest_bytes(const void *data, size_t size, uint8_t digest[32])
{
    GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(checksum, data, size);
    gsize digest_size = 32;
    g_checksum_get_digest(checksum, digest, &digest_size);
    g_checksum_free(checksum);
}

static void digest_hex(const uint8_t digest[32], char output[65])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        output[i * 2] = digits[digest[i] >> 4];
        output[i * 2 + 1] = digits[digest[i] & 15];
    }
    output[64] = '\0';
}

static int ensure_registry(void)
{
    if (!registry_initialized) {
        if (lat_aot_v2_registry_init(&registry)) {
            return -1;
        }
        registry_initialized = true;
    }
    if (!runtime_bound) {
        if (bind_runtime_targets() ||
            lat_aot_runtime_bind_syscall(raise_syscall_through_lat, NULL)) {
            return -1;
        }
        runtime_bound = true;
    }
    return 0;
}

static void *signal_invalidation_test_worker(void *opaque)
{
    (void)opaque;
    /*
     * Keep the production signal path read-only except for the test
     * handshake.  The writer uses the normal range invalidation path while
     * the reader retains the immutable module and instance records needed to
     * translate the faulting host PC.
     */
    while (atomic_load_explicit(&signal_invalidation_test_state,
                                memory_order_acquire) !=
           LAT_AOT_V2_SIGNAL_TEST_READER) {
        sched_yield();
    }
    LatAotModuleInstanceV2 *instance = atomic_load_explicit(
        &signal_invalidation_test_instance, memory_order_acquire);
    if (instance &&
        atomic_load_explicit(&instance->active, memory_order_acquire)) {
        latc_aot_v2_invalidate_range(
            NULL, instance->guest_begin,
            instance->guest_end - instance->guest_begin,
            LATC_AOT_V2_INVALIDATE_UNMAP);
        if (!atomic_load_explicit(&instance->active, memory_order_acquire)) {
            atomic_fetch_add(&signal_invalidation_overlaps, 1);
        }
    }
    atomic_store_explicit(&signal_invalidation_test_state,
                          LAT_AOT_V2_SIGNAL_TEST_WRITER,
                          memory_order_release);
    return NULL;
}

static int ensure_signal_invalidation_test_worker(void)
{
    if (!signal_invalidation_test ||
        signal_invalidation_test_worker_started) {
        return 0;
    }
    pthread_t worker;
    if (pthread_create(&worker, NULL, signal_invalidation_test_worker, NULL) ||
        pthread_detach(worker)) {
        errno = EBUSY;
        return -1;
    }
    signal_invalidation_test_worker_started = true;
    return 0;
}

static LatAotV2RuntimeModule *find_runtime_module(const uint8_t digest[32])
{
    for (LatAotV2RuntimeModule *module = runtime_modules; module;
         module = module->next) {
        if (!memcmp(module->loaded.note.source_sha256, digest, 32)) {
            return module;
        }
    }
    return NULL;
}

static char *read_owned_manifest(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return NULL;
    }
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_uid != geteuid() || status.st_nlink != 1 ||
        (status.st_mode & 0222) || status.st_size <= 0 ||
        status.st_size >= 4096) {
        close(fd);
        errno = ENOEXEC;
        return NULL;
    }
    char *contents = g_malloc((size_t)status.st_size + 1);
    size_t done = 0;
    while (contents && done < (size_t)status.st_size) {
        ssize_t count = read(fd, contents + done,
                             (size_t)status.st_size - done);
        if (count > 0) {
            done += (size_t)count;
        } else if (count < 0 && errno == EINTR) {
            continue;
        } else {
            g_free(contents);
            contents = NULL;
            errno = count == 0 ? ENOEXEC : errno;
            break;
        }
    }
    close(fd);
    if (!contents) {
        return NULL;
    }
    contents[done] = '\0';
    *size = done;
    return contents;
}

static bool supported_manifest_version(const char *contents)
{
    const char *field = strstr(contents, "\"version\":");
    if (!field) return false;
    const char *begin = field + strlen("\"version\":");
    char *end = NULL;
    unsigned long version = strtoul(begin, &end, 10);
    return end != begin && (*end == ',' || *end == '}') &&
           version == 8;
}

static GPtrArray *read_module_manifest(const char *cache,
                                       const char source_hex[65],
                                       const uint8_t config_sha256[32],
                                       char *error, size_t error_size)
{
    char *index_name = g_strdup_printf("%s.current", source_hex);
    char *index_path = g_build_filename(cache, index_name, NULL);
    g_free(index_name);
    size_t size = 0;
    char *contents = read_owned_manifest(index_path, &size);
    if (!contents) {
        g_free(index_path);
        return NULL;
    }
    g_free(index_path);
    if (!size || size >= 4096 || !supported_manifest_version(contents)) {
        snprintf(error, error_size, "AOT v2 module manifest is invalid");
        g_free(contents);
        errno = ENOEXEC;
        return NULL;
    }
    char config_hex[65], *config_field = NULL;
    digest_hex(config_sha256, config_hex);
    config_field = g_strdup_printf("\"config_sha256\":\"%s\"", config_hex);
    bool config_matches = strstr(contents, config_field) != NULL;
    g_free(config_field);
    if (!config_matches) {
        snprintf(error, error_size,
                 "AOT v2 module manifest effective configuration mismatch");
        g_free(contents);
        errno = ENOEXEC;
        return NULL;
    }
    GPtrArray *modules = g_ptr_array_new_with_free_func(g_free);
    char *cursor = strstr(contents, "\"module\":\"");
    if (!cursor) {
        snprintf(error, error_size, "AOT v2 module manifest has no module");
        g_ptr_array_free(modules, TRUE);
        g_free(contents);
        errno = ENOEXEC;
        return NULL;
    }
    cursor += strlen("\"module\":\"");
    char *end = strchr(cursor, '\"');
    if (end && end != cursor && end - cursor < 192 &&
        !memchr(cursor, '/', end - cursor) && end - cursor > 3 &&
        !memcmp(end - 3, ".so", 3) && !strncmp(cursor, source_hex, 64)) {
        g_ptr_array_add(modules, g_strndup(cursor, end - cursor));
    }
    g_free(contents);
    if (modules->len != 1) {
        snprintf(error, error_size, "AOT v2 module manifest is invalid");
        g_ptr_array_free(modules, TRUE);
        errno = ENOEXEC;
        return NULL;
    }
    return modules;
}

static void recycle_retired_instances_locked(void)
{
    if (registry_initialized) {
        lat_aot_v2_registry_drain(&registry);
        LatAotRegistryCountsV2 counts;
        lat_aot_v2_registry_counts(&registry, &counts);
        if (counts.readers || counts.retired_snapshots) {
            return;
        }
    }
    LatAotV2RuntimeInstance **link = &runtime_instances_retired;
    while (*link) {
        LatAotV2RuntimeInstance *runtime = *link;
        if (atomic_load_explicit(&runtime->instance.readers,
                                 memory_order_seq_cst)) {
            link = &runtime->next;
            continue;
        }
        *link = runtime->next;
        runtime->next = runtime_instances_free;
        runtime_instances_free = runtime;
        atomic_fetch_sub_explicit(&runtime_instance_retired_count, 1,
                                  memory_order_release);
        atomic_fetch_add_explicit(&runtime_instance_free_count, 1,
                                  memory_order_release);
    }
}

static LatAotV2RuntimeInstance *allocate_runtime_instance_locked(void)
{
    recycle_retired_instances_locked();
    LatAotV2RuntimeInstance *runtime = runtime_instances_free;
    if (runtime) {
        runtime_instances_free = runtime->next;
        atomic_fetch_sub_explicit(&runtime_instance_free_count, 1,
                                  memory_order_release);
        /*
         * Cached targets retain this stable address.  Do not overwrite the
         * atomic active/generation/readers fields while a stale cache can
         * still probe them.  Inactive plus the bumped generation prevents a
         * stale cache from reading the fields reset below.
         */
        runtime->instance.module = NULL;
        runtime->instance.guest_load_bias = 0;
        runtime->instance.guest_begin = 0;
        runtime->instance.guest_end = 0;
        runtime->instance.exec_range_count = 0;
        memset(runtime->instance.exec_ranges, 0,
               sizeof(runtime->instance.exec_ranges));
        runtime->runtime_module = NULL;
        atomic_store_explicit(&runtime->stats, NULL, memory_order_relaxed);
        g_free(runtime->guest_pages);
        runtime->guest_pages = NULL;
        runtime->guest_page_storage_count = 0;
        memset(runtime->guest_slots, 0, sizeof(runtime->guest_slots));
        runtime->guest_slot_count = 0;
        runtime->handled_invalidation_generation = 0;
        runtime->next = NULL;
    } else {
        runtime = g_new0(LatAotV2RuntimeInstance, 1);
        if (runtime) {
            atomic_fetch_add_explicit(&runtime_instance_allocated_count, 1,
                                      memory_order_release);
        }
    }
    return runtime;
}

static void release_unused_runtime_instance_locked(
    LatAotV2RuntimeInstance *runtime)
{
    runtime->next = runtime_instances_free;
    runtime_instances_free = runtime;
    atomic_fetch_add_explicit(&runtime_instance_free_count, 1,
                              memory_order_release);
}

static int register_module_instance(LatAotV2RuntimeModule *module,
                                    uint64_t load_bias,
                                    uint64_t guest_begin,
                                    uint64_t guest_end,
                                    const LatAotGuestRangeV2 *exec_ranges,
                                    uint32_t exec_range_count,
                                    LatAotV2RuntimeInstance **result)
{
    LatAotV2RuntimeInstance *runtime_instance =
        allocate_runtime_instance_locked();
    if (!runtime_instance) {
        errno = ENOMEM;
        return -1;
    }
    runtime_instance->runtime_module = module;
    runtime_instance->instance.module = &module->loaded;
    runtime_instance->instance.guest_load_bias = load_bias;
    runtime_instance->instance.guest_begin = guest_begin;
    runtime_instance->instance.guest_end = guest_end;
    if (exec_range_count > LAT_AOT_V2_MAX_EXEC_RANGES) {
        release_unused_runtime_instance_locked(runtime_instance);
        errno = E2BIG;
        return -1;
    }
    if (exec_range_count) {
        runtime_instance->instance.exec_range_count = exec_range_count;
        memcpy(runtime_instance->instance.exec_ranges, exec_ranges,
               exec_range_count * sizeof(*exec_ranges));
    } else {
        runtime_instance->instance.exec_range_count = 1;
        runtime_instance->instance.exec_ranges[0] = (LatAotGuestRangeV2) {
            .begin = guest_begin,
            .end = guest_end,
        };
    }
    const LatAotModuleV2 *descriptor = module->loaded.descriptor;
    size_t address_count = descriptor->guest_slot_end -
                           descriptor->guest_slot_begin;
    int two_level = !!(descriptor->module_flags &
                       LAT_AOT_MODULE_TWO_LEVEL_GUEST_SLOTS);
    int three_level = !!(descriptor->module_flags &
                         LAT_AOT_MODULE_THREE_LEVEL_GUEST_SLOTS);
    if (two_level || three_level) {
        size_t leaf_page_count =
            (address_count + LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT - 1) /
            LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT;
        size_t root_count = three_level ?
            (leaf_page_count + LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT - 1) /
                LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT : 0;
        runtime_instance->guest_page_storage_count =
            (leaf_page_count + root_count) *
            LAT_AOT_V2_GUEST_PAGE_SLOT_COUNT;
        runtime_instance->guest_pages = g_new0(
            uint64_t, runtime_instance->guest_page_storage_count);
        if (runtime_instance->guest_page_storage_count &&
            !runtime_instance->guest_pages) {
            release_unused_runtime_instance_locked(runtime_instance);
            errno = ENOMEM;
            return -1;
        }
    }
    size_t context_slot_count = 0;
    if (lat_aot_v2_context_apply_guest_table(
            descriptor, load_bias,
            runtime_instance->guest_slots +
                LAT_AOT_V2_CONTEXT_GUEST_SLOT_LIMIT,
            runtime_instance->guest_pages,
            runtime_instance->guest_page_storage_count,
            &context_slot_count)) {
        release_unused_runtime_instance_locked(runtime_instance);
        return -1;
    }
    runtime_instance->guest_slot_count = context_slot_count;
    atomic_store_explicit(&latc_aot_v2_dispatch_state, LATC_AOT_V2_DISPATCH_NORMAL,
                          memory_order_release);
    if (lat_aot_v2_registry_register(&registry,
                                     &runtime_instance->instance)) {
        release_unused_runtime_instance_locked(runtime_instance);
        return -1;
    }
    runtime_instance->next = runtime_instances;
    runtime_instances = runtime_instance;
    atomic_fetch_add_explicit(&runtime_instance_live_count, 1,
                              memory_order_release);
    if (result) {
        *result = runtime_instance;
    }
    atomic_store_explicit(&active, true, memory_order_release);
    atomic_fetch_add_explicit(&registry_generation, 1, memory_order_release);
    return 0;
}

static int run_lifecycle_stress(LatAotV2RuntimeModule *module)
{
    const char *value = getenv("LATX_AOT_V2_TEST_LIFECYCLE_ROUNDS");
    if (!value || !*value) {
        return 0;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long rounds = strtoull(value, &end, 10);
    if (errno || !end || *end || !rounds) {
        errno = EINVAL;
        return -1;
    }
    const uint64_t guest_begin = UINT64_C(0x400000000000);
    const uint64_t guest_end = guest_begin + UINT64_C(0x200000);
    LatAotGuestRangeV2 exec_range = {
        .begin = guest_begin,
        .end = guest_end,
    };
    size_t allocated_before = atomic_load_explicit(
        &runtime_instance_allocated_count, memory_order_acquire);
    size_t live_before = atomic_load_explicit(
        &runtime_instance_live_count, memory_order_acquire);
    for (unsigned long long i = 0; i < rounds; i++) {
        if (register_module_instance(module, guest_begin, guest_begin,
                                     guest_end, &exec_range, 1, NULL)) {
            return -1;
        }
        latc_aot_v2_invalidate_range(
            NULL, guest_begin, guest_end - guest_begin,
            LATC_AOT_V2_INVALIDATE_CODE_WRITE);
    }
    pthread_mutex_lock(&elf_tracker_lock);
    recycle_retired_instances_locked();
    pthread_mutex_unlock(&elf_tracker_lock);
    LatAotRegistryCountsV2 registry_counts;
    lat_aot_v2_registry_counts(&registry, &registry_counts);
    size_t live = atomic_load_explicit(&runtime_instance_live_count,
                                       memory_order_acquire);
    size_t retired = atomic_load_explicit(&runtime_instance_retired_count,
                                          memory_order_acquire);
    size_t free_count = atomic_load_explicit(&runtime_instance_free_count,
                                             memory_order_acquire);
    size_t allocated = atomic_load_explicit(
        &runtime_instance_allocated_count, memory_order_acquire);
    if (live != live_before || retired || free_count != 1 ||
        allocated > allocated_before + 1 || registry_counts.readers ||
        registry_counts.retired_snapshots) {
        fprintf(stderr,
                "latx: AOT v2 lifecycle stress failed rounds=%llu "
                "live=%zu retired=%zu free=%zu allocated=%zu "
                "registry_readers=%zu registry_retired=%zu\n",
                rounds, live, retired, free_count, allocated,
                registry_counts.readers,
                registry_counts.retired_snapshots);
        errno = EBUSY;
        return -1;
    }
    fprintf(stderr,
            "latx: AOT v2 lifecycle stress PASS rounds=%llu "
            "live=%zu retired=%zu free=%zu allocated=%zu "
            "registry_retired=%zu\n",
            rounds, live, retired, free_count, allocated,
            registry_counts.retired_snapshots);
    return 0;
}

static int load_cached_modules(const uint8_t source_sha256[32],
                                bool legacy_fast_cache,
                                char *error, size_t error_size)
{
    const char *cache = lat_aot_cache_path();
    if (!cache || !*cache || !effective_config_ready) {
        return 0;
    }
    if (ensure_registry()) {
        snprintf(error, error_size, "cannot initialize AOT v2 registry: %s",
                 strerror(errno));
        return -1;
    }
    if (aot_v2_collect_only) {
        return 0;
    }
    LatAotV2RuntimeModule *module = find_runtime_module(source_sha256);
    if (!module) {
        char source_hex[65];
        digest_hex(source_sha256, source_hex);
        LatAotExpectedV2 expected = {0};
        memcpy(expected.source_sha256, source_sha256,
               sizeof(expected.source_sha256));
        digest_bytes(LATC_BUILD_ID, strlen(LATC_BUILD_ID),
                     expected.codegen_id);
        expected.available_features = available_aot_features();
        memcpy(expected.translation_config_sha256, effective_config_digest,
               sizeof(expected.translation_config_sha256));
        expected.flags = LAT_AOT_EXPECT_V2_REQUIRE_CONFIG;
        for (unsigned int attempt = 0; attempt < 2; attempt++) {
            GPtrArray *basenames = read_module_manifest(
                cache, source_hex, effective_config_digest, error, error_size);
            if (!basenames) {
                if (errno == ENOENT) {
                    error[0] = '\0';
                    return 0;
                }
                return -1;
            }
            bool retry_manifest = false;
            for (guint i = 0; i < basenames->len; i++) {
                const char *basename = g_ptr_array_index(basenames, i);
                char *path = g_build_filename(cache, basename, NULL);
                module = g_new0(LatAotV2RuntimeModule, 1);
                if (!path || !module) {
                    g_free(module);
                    g_free(path);
                    g_ptr_array_free(basenames, TRUE);
                    errno = ENOMEM;
                    return -1;
                }
                errno = 0;
                if (lat_aot_v2_module_open(path, &expected, &module->loaded,
                                           error, error_size)) {
                    int saved_errno = errno;
                    if (getenv("LATX_AOT_V2_TRACE_LOAD")) {
                        fprintf(stderr,
                                "latx: AOT v2 module open failed path=%s "
                                "errno=%d error=%s\n",
                                path, saved_errno, error);
                    }
                    g_free(module);
                    g_free(path);
                    if (saved_errno == ENOENT && attempt == 0) {
                        retry_manifest = true;
                        break;
                    }
                    g_ptr_array_free(basenames, TRUE);
                    errno = saved_errno;
                    return -1;
                }
                if (getenv("LATX_AOT_V2_TRACE_LOAD")) {
                    fprintf(stderr,
                            "latx: AOT v2 module open path=%s codegen=8388230...\n",
                            path);
                }
                if (register_host_module(module)) {
                    int saved_errno = errno;
                    if (!error[0]) {
                        snprintf(error, error_size,
                                 "cannot index AOT v2 host module: %s",
                                 strerror(saved_errno));
                    }
                    if (getenv("LATX_AOT_V2_TRACE_LOAD")) {
                        fprintf(stderr,
                                "latx: AOT v2 host index failed path=%s: %s\n",
                                path, error);
                    }
                    dlclose(module->loaded.dl_handle);
                    close(module->loaded.backing_fd);
                    g_free(module);
                    g_free(path);
                    g_ptr_array_free(basenames, TRUE);
                    errno = saved_errno;
                    return -1;
                }
                /* The untagged legacy cache is only safe for immutable
                 * non-PIE ET_EXEC mappings. */
                module->legacy_fast_cache = legacy_fast_cache;
                module->path = path;
                module->next = runtime_modules;
                runtime_modules = module;
                if (getenv("LATX_AOT_V2_TRACE_LOAD")) {
                    fprintf(stderr,
                            "latx: AOT v2 module loaded path=%s\n", path);
                }
            }
            g_ptr_array_free(basenames, TRUE);
            if (!retry_manifest) {
                break;
            }
            error[0] = '\0';
            if (attempt == 1) {
                errno = ENOENT;
                return -1;
            }
        }
    }
    return find_runtime_module(source_sha256) ? 1 : 0;
}

static int register_discovered_module(const LatGuestElfInfoV2 *info,
                                      LatAotV2RuntimeInstance **instance,
                                      char *error, size_t error_size)
{
    if (instance) {
        *instance = NULL;
    }
    int loaded = load_cached_modules(info->source_sha256,
                                     info->elf_type == ET_EXEC &&
                                     info->load_bias == 0,
                                     error, error_size);
    if (loaded <= 0) {
        return loaded;
    }
    if (info->load_bias > UINT64_MAX - info->preferred_base) {
        snprintf(error, error_size, "AOT v2 descriptor load bias overflows");
        errno = EOVERFLOW;
        return -1;
    }
    int registered = 0;
    LatAotGuestRangeV2 ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];
    for (uint16_t i = 0; i < info->exec_range_count; i++) {
        ranges[i] = (LatAotGuestRangeV2) {
            .begin = info->exec_ranges[i].begin,
            .end = info->exec_ranges[i].end,
        };
    }
    for (LatAotV2RuntimeModule *module = runtime_modules; module;
         module = module->next) {
        if (memcmp(module->loaded.note.source_sha256,
                   info->source_sha256, 32)) continue;
        LatAotV2RuntimeInstance *current = NULL;
        if (register_module_instance(module,
                                     info->load_bias + info->preferred_base,
                                     info->guest_begin, info->guest_end,
                                     ranges,
                                     info->exec_range_count, &current)) {
            if (getenv("LATX_AOT_V2_TRACE_LOAD")) {
                fprintf(stderr,
                        "latx: AOT v2 instance registration failed: %s\n",
                        error);
            }
            snprintf(error, error_size, "cannot register AOT v2 instance: %s",
                     strerror(errno));
            return -1;
        }
        if (!registered && instance) *instance = current;
        registered++;
    }
    if (getenv("LATX_AOT_V2_TRACE_LOAD")) {
        fprintf(stderr, "latx: AOT v2 instances registered=%d\n", registered);
    }
    return registered ? 1 : 0;
}

static bool mapped_exec_bytes_match(int fd, const LatGuestElfInfoV2 *info,
                                    bool *changed)
{
    Elf64_Ehdr header;
    if (pread(fd, &header, sizeof(header), 0) != sizeof(header) ||
        header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
        header.e_phnum > 4096) {
        return 0;
    }
    size_t phdr_size = (size_t)header.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = g_malloc(phdr_size);
    if (!phdrs || pread(fd, phdrs, phdr_size, header.e_phoff) !=
                      (ssize_t)phdr_size) {
        g_free(phdrs);
        return 0;
    }
    unsigned char file_bytes[TARGET_PAGE_SIZE];
    unsigned char guest_bytes[TARGET_PAGE_SIZE];
    int matches = 1;
    unsigned compared = 0;
    for (uint16_t i = 0; i < header.e_phnum && matches; i++) {
        const Elf64_Phdr *phdr = &phdrs[i];
        if (phdr->p_type != PT_LOAD || !(phdr->p_flags & PF_X) ||
            !phdr->p_filesz) {
            continue;
        }
        if (phdr->p_vaddr > UINT64_MAX - info->load_bias ||
            phdr->p_filesz > UINT64_MAX - (info->load_bias + phdr->p_vaddr) ||
            phdr->p_offset > INT64_MAX ||
            phdr->p_filesz > INT64_MAX - phdr->p_offset) {
            matches = 0;
            break;
        }
        uint64_t guest = info->load_bias + phdr->p_vaddr;
        if (guest < info->guest_begin ||
            guest + phdr->p_filesz > info->guest_end) {
            matches = 0;
            break;
        }
        compared++;
        uint64_t done = 0;
        while (done < phdr->p_filesz) {
            uint64_t addr = guest + done;
            size_t count = MIN(TARGET_PAGE_SIZE - (addr & ~TARGET_PAGE_MASK),
                               phdr->p_filesz - done);
            unsigned flags = page_get_flags(addr);
            if ((flags & (PAGE_READ | PAGE_EXEC | PAGE_WRITE_ORG)) !=
                    (PAGE_READ | PAGE_EXEC) ||
                ((info->initial_exec_reservation || info->shared_exec_file_page) &&
                 (flags & PAGE_ANON)) ||
                pread(fd, file_bytes, count, phdr->p_offset + done) !=
                    (ssize_t)count ||
                !read_mapped_guest_bytes(addr, guest_bytes, count)) {
                matches = 0;
                break;
            }
            if (memcmp(guest_bytes, file_bytes, count)) {
                if (changed) *changed = true;
                matches = 0;
                break;
            }
            done += count;
        }
    }
    g_free(phdrs);
    return matches && compared;
}

static int verify_discovered_exec_mapping(int fd,
                                           const LatGuestElfInfoV2 *info,
                                           void *opaque)
{
    const LatAotV2PendingMapping *pending = opaque;

    if (!have_mmap_lock()) {
        errno = EAGAIN;
        return -1;
    }
    for (LatAotV2SourceMapping *source = source_mappings; source;
         source = source->next) {
        if (source->mapping_id != pending->mapping_id ||
            source->guest_start != info->exec_ranges[0].begin) {
            continue;
        }
        if (!mapped_exec_bytes_match(fd, info, NULL)) {
            break;
        }
        if (info->initial_exec_reservation) {
            /* Keep the code source when the loader replaces the reservation tail. */
            source->mapping_size = info->exec_ranges[0].end - source->guest_start;
            source->reservation_origin = true;
        }
        return 0;
    }
    errno = ENOEXEC;
    return -1;
}

bool latc_aot_v2_revalidate_range(uint64_t guest_start,
                                  uint64_t mapping_size)
{
    if (!mapping_size || guest_start > UINT64_MAX - mapping_size ||
        !latc_aot_v2_mapping_enabled()) {
        return false;
    }
    uint64_t guest_end = guest_start + mapping_size;
    bool registered = false;
    mmap_lock();
    pthread_mutex_lock(&elf_tracker_lock);
    for (LatAotV2SourceMapping *source = source_mappings; source;
         source = source->next) {
        uint64_t source_end = source->guest_start + source->mapping_size;
        if (guest_start >= source_end || guest_end <= source->guest_start) {
            continue;
        }
        LatGuestElfInfoV2 info;
        char error[256] = {0};
        bool changed = false;
        if (lat_guest_elf_inspect_mapping_v2(
                source->fd, source->guest_start, source->mapping_size,
                source->file_offset, TARGET_PAGE_SIZE, &info,
                error, sizeof(error))) {
            atomic_fetch_add(&revalidation_failures, 1);
            continue;
        }
        info.initial_exec_reservation |= source->reservation_origin;
        if (!mapped_exec_bytes_match(source->fd, &info, &changed)) {
            if (changed) {
                atomic_fetch_add(&revalidation_changed_code, 1);
            }
            atomic_fetch_add(&revalidation_failures, 1);
            continue;
        }
        bool overlaps_exec = false;
        for (uint16_t i = 0; i < info.exec_range_count; i++) {
            overlaps_exec |= guest_start < info.exec_ranges[i].end &&
                             guest_end > info.exec_ranges[i].begin;
        }
        if (!overlaps_exec) {
            continue;
        }
        record_elf_provenance(source, &info);
        LatAotV2RuntimeInstance *instance = NULL;
        int64_t registration_start = g_get_monotonic_time();
        int result = register_discovered_module(&info, &instance,
                                                error, sizeof(error));
        uint64_t registration_ns =
            (g_get_monotonic_time() - registration_start) * 1000;
        if (result > 0 && instance) {
            LatAotV2ModuleStats *stats = add_module_stats(
                &info, LAT_AOT_V2_MODULE_REGISTERED, source->fd);
            if (stats) {
                atomic_store_explicit(&stats->registration_ns,
                                      registration_ns,
                                      memory_order_release);
                attach_instance_stats(instance, stats);
            }
            atomic_fetch_add(&revalidated_instances, 1);
            registered = true;
            break;
        }
        if (result < 0 && errno != EEXIST) {
            atomic_fetch_add(&revalidation_failures, 1);
            if (getenv("LATX_AOT_V2_REPORT")) {
                fprintf(stderr,
                        "latx: AOT v2 revalidation rejected source: %s\n",
                        error[0] ? error : strerror(errno));
            }
        }
    }
    pthread_mutex_unlock(&elf_tracker_lock);
    mmap_unlock();
    return registered;
}

bool latc_aot_v2_note_mremap(CPUState *cpu, uint64_t old_start,
                             uint64_t old_size, uint64_t new_start,
                             uint64_t new_size, bool keep_old)
{
    LatAotV2SourceMapping *moved = NULL;

    if (!old_size || old_size != new_size ||
        old_start > UINT64_MAX - old_size ||
        new_start > UINT64_MAX - new_size) {
        if (!keep_old) {
            latc_aot_v2_invalidate_range(cpu, old_start, old_size,
                                         LATC_AOT_V2_INVALIDATE_UNMAP);
        }
        latc_aot_v2_invalidate_range(cpu, new_start, new_size,
                                     LATC_AOT_V2_INVALIDATE_MAP_FIXED);
        return false;
    }

    pthread_mutex_lock(&elf_tracker_lock);
    for (LatAotV2SourceMapping *source = source_mappings; source;
         source = source->next) {
        if (source->guest_start != old_start ||
            source->mapping_size != old_size) {
            continue;
        }
        moved = g_new0(LatAotV2SourceMapping, 1);
        if (moved) {
            moved->fd = fcntl(source->fd, F_DUPFD_CLOEXEC, 3);
            if (moved->fd < 0) {
                g_free(moved);
                moved = NULL;
            } else {
                moved->guest_start = new_start;
                moved->mapping_size = new_size;
                moved->file_offset = source->file_offset;
                moved->reservation_origin = source->reservation_origin;
            }
        }
        break;
    }
    pthread_mutex_unlock(&elf_tracker_lock);

    if (!keep_old) {
        latc_aot_v2_invalidate_range(cpu, old_start, old_size,
                                     LATC_AOT_V2_INVALIDATE_UNMAP);
    }
    if (new_start != old_start || keep_old) {
        latc_aot_v2_invalidate_range(cpu, new_start, new_size,
                                     LATC_AOT_V2_INVALIDATE_MAP_FIXED);
    }
    if (!moved) {
        return false;
    }
    pthread_mutex_lock(&elf_tracker_lock);
    moved->next = source_mappings;
    source_mappings = moved;
    pthread_mutex_unlock(&elf_tracker_lock);
    return latc_aot_v2_revalidate_range(new_start, new_size);
}

static int inspect_source(const char *path, LatAotExpectedV2 *expected,
                          uint64_t *guest_base, uint64_t *guest_end,
                          LatAotGuestRangeV2 *exec_ranges,
                          uint32_t *exec_range_count,
                          char *error, size_t error_size)
{
    *exec_range_count = 0;
    gchar *file = NULL;
    gsize size = 0;
    if (!g_file_get_contents(path, &file, &size, NULL) ||
        size < sizeof(Elf64_Ehdr)) {
        snprintf(error, error_size, "cannot read x86 source ELF");
        g_free(file);
        return -1;
    }
    const Elf64_Ehdr *elf = (const void *)file;
    if (memcmp(elf->e_ident, ELFMAG, SELFMAG) ||
        elf->e_ident[EI_CLASS] != ELFCLASS64 ||
        elf->e_machine != EM_X86_64 ||
        elf->e_type != ET_EXEC ||
        elf->e_phentsize != sizeof(Elf64_Phdr) || !elf->e_phnum ||
        elf->e_phoff > size ||
        elf->e_phnum > (size - elf->e_phoff) / sizeof(Elf64_Phdr)) {
        snprintf(error, error_size, "source is not a supported x86-64 ELF");
        g_free(file);
        return -1;
    }
    const Elf64_Phdr *phdrs = (const void *)(file + elf->e_phoff);
    uint64_t begin = UINT64_MAX;
    uint64_t end = 0;
    for (uint16_t i = 0; i < elf->e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) {
            continue;
        }
        begin = MIN(begin, phdrs[i].p_vaddr);
        if (phdrs[i].p_vaddr > UINT64_MAX - phdrs[i].p_memsz) {
            snprintf(error, error_size, "source load range overflows");
            g_free(file);
            return -1;
        }
        end = MAX(end, phdrs[i].p_vaddr + phdrs[i].p_memsz);
        if (phdrs[i].p_flags & PF_X) {
            uint64_t exec_begin = phdrs[i].p_vaddr & TARGET_PAGE_MASK;
            uint64_t exec_end = TARGET_PAGE_ALIGN(
                phdrs[i].p_vaddr + phdrs[i].p_memsz);
            if (!exec_end || exec_end <= exec_begin ||
                (*exec_range_count &&
                 exec_begin < exec_ranges[*exec_range_count - 1].begin)) {
                snprintf(error, error_size,
                         "source executable ranges are invalid");
                g_free(file);
                return -1;
            }
            if (*exec_range_count &&
                exec_begin <= exec_ranges[*exec_range_count - 1].end) {
                exec_ranges[*exec_range_count - 1].end = MAX(
                    exec_ranges[*exec_range_count - 1].end, exec_end);
            } else {
                if (*exec_range_count == LAT_GUEST_ELF_MAX_EXEC_RANGES) {
                    snprintf(error, error_size,
                             "source has too many executable ranges");
                    g_free(file);
                    return -1;
                }
                exec_ranges[(*exec_range_count)++] = (LatAotGuestRangeV2) {
                    .begin = exec_begin,
                    .end = exec_end,
                };
            }
        }
    }
    if (begin != UINT64_MAX) {
        begin &= TARGET_PAGE_MASK;
        end = TARGET_PAGE_ALIGN(end);
    }
    if (begin == UINT64_MAX || end <= begin || !*exec_range_count) {
        snprintf(error, error_size,
                 "source has no loadable executable range");
        g_free(file);
        return -1;
    }
    lat_file_digest_bytes(file, size, expected->source_sha256);
    digest_bytes(LATC_BUILD_ID, strlen(LATC_BUILD_ID), expected->codegen_id);
    expected->available_features = available_aot_features();
    *guest_base = begin;
    *guest_end = end;
    g_free(file);
    return 0;
}

static int prepare_key_journal_config(char *error, size_t size)
{
    if (!effective_config_ready) {
        snprintf(error, size, "effective configuration unavailable");
        return -1;
    }
    int fd = sealed_config_fd("latc-journal-config", effective_config,
                              error, size);
    if (fd < 0) return -1;
    memcpy(key_journal_config_digest, effective_config_digest,
           sizeof(key_journal_config_digest));
    key_journal_config_fd = fd;
    return 0;
}

static bool key_journal_epoch_id(const char *epoch, uint64_t *id)
{
    uint64_t value = 0;

    if (!epoch || strlen(epoch) != 32) return false;
    for (unsigned i = 0; i < 8; i++) {
        int high = g_ascii_xdigit_value(epoch[2 * i]);
        int low = g_ascii_xdigit_value(epoch[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        value |= (uint64_t)((high << 4) | low) << (8 * i);
    }
    *id = value;
    return true;
}

static int register_broker_journal(LatAotV2ModuleStats *stats, char *error,
                                   size_t size)
{
    uint64_t request = atomic_fetch_add(&compiler_request_sequence, 1) + 1;
    int channel = atomic_load(&submission_channel);
    int result = channel >= 0 ?
        latcd_client_channel_register_journal(channel, stats->source_fd,
            key_journal_config_fd, stats->source_sha256, 65536, request,
            stats->journal_epoch, error, size) :
        latcd_client_register_journal(lat_aot_socket_path(), stats->source_fd,
            key_journal_config_fd, stats->source_sha256, 65536, request,
            stats->journal_epoch, error, size);
    if (!result && !key_journal_epoch_id(stats->journal_epoch,
                                         &stats->journal_id)) {
        stats->journal_epoch[0] = 0;
        snprintf(error, size, "invalid journal epoch response");
        return -1;
    }
    if (!result && !latc_aot_v2_record_journal_epoch(stats->journal_epoch, false)) {
        stats->journal_epoch[0] = 0;
        stats->journal_id = 0;
        snprintf(error, size, "cannot protect journal epoch objects");
        return -1;
    }
    return result;
}

static int append_broker_journal(LatAotV2ModuleStats *stats,
                                 const LatTbKey *key, char *error, size_t size)
{
    int channel = atomic_load(&submission_channel);
    int result;

    if (channel >= 0) {
        result = latcd_client_channel_append_journal(channel, stats->source_fd,
            key_journal_config_fd, stats->source_sha256, stats->journal_id,
            key->guest_rva, error, size);
    } else if (!lat_aot_ensure_daemon()) {
        snprintf(error, size, "latcd unavailable for journal append");
        return -1;
    } else {
        result = latcd_client_append_journal(lat_aot_socket_path(),
            stats->source_fd, key_journal_config_fd, stats->source_sha256,
            stats->journal_id, key->guest_rva, error, size);
    }
    return result;
}

static int open_key_journal(LatAotV2ModuleStats *stats, char *error, size_t size)
{
    return stats->journal_epoch[0] ? 0 :
        register_broker_journal(stats, error, size);
}

typedef struct LatBitmapAttach {
    LatAotV2ModuleStats *stats;
    LatKeyBitmap *bitmap;
    char error[256];
} LatBitmapAttach;

static bool bitmap_build_identity(uint8_t build[32], uint8_t codegen[32])
{
    const char *build_id = LATC_BUILD_ID;
    if (strlen(build_id) != 64) {
        return false;
    }
    for (unsigned i = 0; i < 32; i++) {
        int hi = g_ascii_xdigit_value(build_id[2*i]);
        int lo = g_ascii_xdigit_value(build_id[2*i+1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        build[i] = (hi << 4) | lo;
    }
    digest_bytes(build_id, 64, codegen);
    return true;
}

static void *attach_key_bitmap(void *opaque)
{
    LatBitmapAttach *attach = opaque;
    LatAotV2ModuleStats *stats = attach->stats;
    if (unshare(CLONE_FILES | CLONE_FS)) {
        snprintf(attach->error, sizeof(attach->error),
                 "cannot isolate journal worker descriptors: %s", strerror(errno));
        return NULL;
    }
    uint8_t build[32], codegen[32];
    if (!bitmap_build_identity(build, codegen)) {
        g_strlcpy(attach->error, "invalid journal build identity", sizeof(attach->error));
        return NULL;
    }
    uint64_t span = 0;
    for (unsigned i = 0; i < stats->key_exec_range_count; i++) {
        span = MAX(span, stats->key_exec_ranges[i].end);
    }
    char source_path[PATH_MAX];
    const char *host_path = NULL;
    if (deferred_keys) {
        char proc_fd[64];
        snprintf(proc_fd, sizeof(proc_fd), "/proc/thread-self/fd/%d", stats->source_fd);
        ssize_t length = readlink(proc_fd, source_path, sizeof(source_path));
        if (length <= 0 || length >= sizeof(source_path) || source_path[0] != '/') {
            g_strlcpy(attach->error, "cannot resolve original image path", sizeof(attach->error));
            return NULL;
        }
        source_path[length] = 0;
        host_path = source_path;
    }
    int config = sealed_config_fd("latc-bitmap-config", effective_config,
                                  attach->error, sizeof(attach->error));
    if (config < 0) return NULL;
    LatKeyJournalIdentity identity;
    char epoch[33];
    int fd = -1;
    int result = latcd_journal_register_bitmap_source(lat_aot_cache_path(),
        stats->source_fd, host_path, stats->source_sha256, build, codegen, config, span,
        LATCD_JOURNAL_DEFAULT_BYTES, &identity, epoch, &fd,
        attach->error, sizeof(attach->error));
    close(config);
    if (result) return NULL;
    LatKeyBitmap *bitmap = g_new0(LatKeyBitmap, 1);
    if (memcmp(identity.config_sha256, effective_config_digest, 32) ||
        !latc_aot_v2_record_journal_epoch(epoch, host_path != NULL)) {
        g_strlcpy(attach->error, "cannot bind or protect journal bitmap", sizeof(attach->error));
    } else if (!lat_key_bitmap_map(fd, span, &identity, bitmap,
                                   attach->error, sizeof(attach->error))) {
        uint32_t flags = LAT_AOT_TB_PARALLEL | LAT_AOT_TB_CODE64;
        if (bitmap->flags == flags) {
            attach->bitmap = bitmap;
        } else {
            lat_key_bitmap_close(bitmap);
            g_strlcpy(attach->error, "wrong journal bitmap mode", sizeof(attach->error));
        }
    }
    close(fd);
    if (!attach->bitmap) g_free(bitmap);
    return NULL;
}

static int run_bitmap_worker(void *(*worker_fn)(void *), void *data)
{
    pthread_t worker;
    sigset_t blocked, previous;
    sigfillset(&blocked);
    sigdelset(&blocked, SIGSEGV);
    sigdelset(&blocked, SIGBUS);
    sigdelset(&blocked, SIGFPE);
    sigdelset(&blocked, SIGILL);
    int error = pthread_sigmask(SIG_SETMASK, &blocked, &previous);
    if (!error) {
        error = pthread_create(&worker, NULL, worker_fn, data);
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
    }
    return error ? error : pthread_join(worker, NULL);
}

static void *map_deferred_bitmaps(void *opaque)
{
    char *error = opaque;
    uint8_t build[32], codegen[32];
    if (unshare(CLONE_FILES | CLONE_FS) || !bitmap_build_identity(build, codegen)) {
        g_strlcpy(error, "cannot isolate deferred bitmap loader", 256);
        return NULL;
    }
    int root = open(protected_journal_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root < 0) {
        g_strlcpy(error, "cannot open recorded bitmap directory", 256);
        return NULL;
    }
    GDir *dir = g_dir_open(protected_journal_root, 0, NULL);
    if (!dir) {
        close(root);
        g_strlcpy(error, "cannot enumerate recorded bitmaps", 256);
        return NULL;
    }
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        if (!strcmp(name, ".staging")) {
            continue;
        }
        int stream = openat(root, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        LatKeyBitmap *bitmap = g_new0(LatKeyBitmap, 1);
        uint8_t source[32];
        bool packed;
        int result = stream < 0 ? -1 : latcd_journal_map_bitmap(stream, name,
            build, codegen, effective_config_digest, bitmap, source, &packed,
            error, 256);
        if (stream >= 0) {
            close(stream);
        }
        if (result || !latc_aot_v2_record_journal_epoch(name, packed)) {
            lat_key_bitmap_close(bitmap);
            g_free(bitmap);
            if (!*error) g_strlcpy(error, "cannot protect recorded bitmap", 256);
            break;
        }
        g_hash_table_insert(deferred_bitmaps, g_bytes_new(source, 32), bitmap);
    }
    g_dir_close(dir);
    close(root);
    return NULL;
}

static LatKeyBitmap *ensure_key_bitmap(LatAotV2ModuleStats *stats,
                                       char *message, size_t size)
{
    /* Pin the tracked source fd across the worker's private-table copy. */
    pthread_mutex_lock(&submission_lock);
    LatKeyBitmap *bitmap = atomic_load_explicit(&stats->key_bitmap, memory_order_acquire);
    if (!bitmap && deferred_bitmaps) {
        g_autoptr(GBytes) source = g_bytes_new_static(stats->source_sha256, 32);
        bitmap = g_hash_table_lookup(deferred_bitmaps, source);
        if (bitmap) {
            atomic_store_explicit(&stats->key_bitmap, bitmap, memory_order_release);
        }
    }
    if (!bitmap) {
        LatBitmapAttach attach = { .stats = stats };
        int error = run_bitmap_worker(attach_key_bitmap, &attach);
        bitmap = attach.bitmap;
        if (error) bitmap = NULL;
        if (bitmap) {
            atomic_store_explicit(&stats->key_bitmap, bitmap, memory_order_release);
        } else {
            g_strlcpy(message, error ? strerror(error) : attach.error, size);
        }
    }
    pthread_mutex_unlock(&submission_lock);
    return bitmap;
}

static void prepare_bitmap_key(target_ulong pc, uint32_t cflags)
{
    LatTbKey key;
    LatAotV2ModuleStats *stats = bitmap_candidate(pc, cflags, &key);
    if (!stats) return;
    char error[256];
    LatKeyBitmap *bitmap = ensure_key_bitmap(stats, error, sizeof(error));
    if (!bitmap) {
        fprintf(stderr, "latx: local journal attachment failed at pc=0x%llx: %s\n",
                (unsigned long long)pc, error);
        _exit(125);
    }
    commit_bitmap_key(bitmap, &key);
}

void latc_aot_v2_prepare_tunnel_key(target_ulong pc, uint32_t cflags)
{
    if (!deferred_keys || have_mmap_lock()) {
        return;
    }
    drain_mappings();
    prepare_bitmap_key(pc, cflags);
}

bool latc_aot_v2_key_retry_service(CPUState *cpu)
{
    if (!key_retry.pending) return false;
    g_assert(!have_mmap_lock() && !cpu->running && !cpu_in_exclusive_context(cpu));
    drain_mappings();
    if (key_bitmap_enabled) {
        prepare_bitmap_key(key_retry.pc, key_retry.cflags);
        goto resume;
    }
    char error[256] = {0};
    /* Match fork/relocation ordering and pin source/channel fds through I/O. */
    pthread_mutex_lock(&submission_lock);
    pthread_mutex_lock(&key_journal_lock);
    LatAotV2ModuleStats *stats = module_stats_for_pc(key_retry.pc);
    bool ok = true;
    if (stats) {
        LatAotV2TbsetEntry candidate = {
            .rva = key_retry.pc - atomic_load(&stats->source_base), .flags = 3,
        };
        bool executable = false;
        for (unsigned i = 0; i < stats->key_exec_range_count; i++) {
            executable |= candidate.rva >= stats->key_exec_ranges[i].begin &&
                candidate.rva < stats->key_exec_ranges[i].end;
        }
        if (!executable) {
            fprintf(stderr, "latx: journal key is outside source executable ranges\n");
            _exit(125);
        }
        pthread_mutex_lock(&tbset_lock);
        bool committed = g_hash_table_contains(stats->committed_tbset, &candidate);
        pthread_mutex_unlock(&tbset_lock);
        if (!committed) {
            LatTbKey key = {.guest_rva = candidate.rva, .flags = candidate.flags};
            bool available = atomic_load(&submission_channel) >= 0 || lat_aot_ensure_daemon();
            if (!available) snprintf(error, sizeof(error), "latcd unavailable for journal registration");
            ok = available && !open_key_journal(stats, error, sizeof(error)) &&
                !append_broker_journal(stats, &key, error, sizeof(error));
            if (ok) {
                LatAotV2TbsetEntry *entry = g_new(LatAotV2TbsetEntry, 1);
                *entry = candidate;
                pthread_mutex_lock(&tbset_lock);
                g_hash_table_add(stats->committed_tbset, entry);
                pthread_mutex_unlock(&tbset_lock);
            }
        }
    }
    pthread_mutex_unlock(&key_journal_lock);
    pthread_mutex_unlock(&submission_lock);
    if (!ok) {
        fprintf(stderr, "latx: journal commit failed before TB execution pc=0x%llx: %s\n",
            (unsigned long long)key_retry.pc, error);
        _exit(125);
    }
resume:
    if (key_retry.atomic_step) cpu->exception_index = -1;
    else {
        cpu->cflags_next_tb = key_retry.outer_cflags;
        key_retry.resume_jrra = true;
        key_retry.resume_pc = key_retry.outer_pc;
        key_retry.resume_cflags = key_retry.outer_cflags;
    }
    key_retry.pending = false;
    return true;
}

static int prepare_explicit_module_slots(const LatAotModuleV2 *descriptor,
                                          uint64_t guest_base,
                                          CPUArchState *env)
{
    if (descriptor->module_flags & (LAT_AOT_MODULE_TWO_LEVEL_GUEST_SLOTS |
                                    LAT_AOT_MODULE_THREE_LEVEL_GUEST_SLOTS)) {
        return 0;
    }
#ifdef CONFIG_LATX_FAST_JMPCACHE
    latx_aot_v2_fast_jmp_cache_forget_slots(env_cpu(env));
#endif
    return lat_aot_v2_context_apply_guest_slots(descriptor, guest_base,
                                                env->tb_jmp_cache_ptr);
}

static bool lease_deferred_cache(const char *cache, GBytes *encoded)
{
    gsize size;
    const void *bytes = g_bytes_get_data(encoded, &size);
    if (latcd_journal_bind_deferred_config(cache, bytes, size)) return false;
    int fd = latcd_journal_open_deferred_config(cache, false);
    if (fd < 0) return false;

    uint8_t actual[LATCD_JOURNAL_CONFIG_LIMIT + 1];
    struct stat st;
    bool ok = size < sizeof(actual) &&
        pread(fd, actual, sizeof(actual), 0) == (ssize_t)size &&
        !memcmp(bytes, actual, size) && !fstat(fd, &st);
    if (ok) {
        pthread_mutex_lock(&protected_object_lock);
        ok = add_protected_object_locked(&st);
        pthread_mutex_unlock(&protected_object_lock);
    }
    /* The mapping retains the flock across fork and guest fd-table changes. */
    void *lease = ok ? mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    close(fd);
    if (lease == MAP_FAILED) return false;
    g_autofree char *dirty = g_build_filename(cache, LATCD_DEFERRED_DIRTY, NULL);
    int marker = open(dirty, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    ok = marker >= 0 ? !close(marker) : errno == EEXIST;
    if (!ok) munmap(lease, size);
    return ok;
}

int latc_aot_v2_prepare(CPUArchState *env)
{
    (void)env;
    if (option_masked_memory) {
        return 0;
    }
    const char *cache = lat_aot_cache_path();
    if (cache) {
        bool configured = lat_aot_deferred_cache();
        if (configured != deferred_keys) {
            fprintf(stderr, "latx: deferred key mode and cache must match\n");
            _exit(125);
        }
        if (deferred_keys &&
            (key_journal_enabled ||
             (lat_aot_module_path() && *lat_aot_module_path()) ||
             aot_v2_strict || aot_v2_reject_miss || !effective_config_ready ||
             !lease_deferred_cache(cache, effective_config))) {
            fprintf(stderr, "latx: incompatible deferred key configuration\n");
            _exit(125);
        }
    } else if (deferred_keys) {
        fprintf(stderr, "latx: deferred key collection requires a multi-generation cache\n");
        _exit(125);
    }
    if (key_bitmap_enabled) {
        if (getenv("LATX_AOT_V2_COLLECT_ONLY")) {
            fprintf(stderr, "latx: local journal cannot be combined with collection overrides\n");
            _exit(125);
        }
        if (!cache || !*cache || !effective_config_ready ||
            (mkdir(cache, 0700) && errno != EEXIST) ||
            latcd_journal_prepare_root(cache)) {
            fprintf(stderr,
                    "latx: local journal requires a private cache and effective configuration\n");
            _exit(125);
        }
        pthread_mutex_lock(&protected_object_lock);
        bool initialized = initialize_protected_journal_root_locked();
        pthread_mutex_unlock(&protected_object_lock);
        if (!initialized) _exit(125);
        if (deferred_keys) {
            char error[256] = {0};
            deferred_bitmaps = g_hash_table_new_full(g_bytes_hash, g_bytes_equal,
                                                    (GDestroyNotify)g_bytes_unref, NULL);
            int status = run_bitmap_worker(map_deferred_bitmaps, error);
            if (status || *error) {
                fprintf(stderr, "latx: cannot preload deferred keys: %s\n",
                        status ? strerror(status) : error);
                _exit(125);
            }
        }
    }
    if (key_journal_enabled && key_journal_config_fd < 0) {
        char error[256] = "missing daemon socket";
        if (!lat_aot_socket_path() ||
            prepare_key_journal_config(error, sizeof(error))) {
            fprintf(stderr, "latx: cannot prepare key journal: %s\n", error);
            _exit(125);
        }
    }
    const char *module_path = lat_aot_module_path();
    const char *source_path = getenv("LATX_AOT_V2_SOURCE");
    bool strict = aot_v2_strict;
    signal_invalidation_test =
        getenv("LATX_AOT_V2_TEST_SIGNAL_INVALIDATION_RACE") != NULL;
    if (!effective_config_ready) {
        return strict ? -1 : 0;
    }
    if (latc_aot_v2_mapping_enabled() &&
        (ensure_registry() || ensure_signal_invalidation_test_worker())) {
        fprintf(stderr, "latx: cannot initialize AOT v2 registry: %s\n",
                strerror(errno));
        return strict ? -1 : 0;
    }
    session_initialize();
    drain_mappings();
    if (deferred_keys && registry_initialized && !latx_wine &&
        !cached_disable_exec && !cached_trace_lookup &&
        !dispatch_miss_tracking) {
        /* Never override a module registration seen at startup. */
        LatcAotV2DispatchState expected = LATC_AOT_V2_DISPATCH_UNDECIDED;
        atomic_compare_exchange_strong_explicit(&latc_aot_v2_dispatch_state, &expected,
            LATC_AOT_V2_DISPATCH_EMPTY_ELF, memory_order_release, memory_order_relaxed);
    }
    if (prepared || !module_path || !*module_path) {
        return 0;
    }
    prepared = true;
    char error[256] = {0};
    LatAotExpectedV2 expected = {
        .available_features = available_aot_features(),
        .flags = LAT_AOT_EXPECT_V2_REQUIRE_CONFIG,
    };
    memcpy(expected.translation_config_sha256, effective_config_digest,
           sizeof(expected.translation_config_sha256));
    uint64_t guest_base;
    uint64_t guest_end;
    LatAotGuestRangeV2 exec_ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];
    uint32_t exec_range_count;
    LatAotV2RuntimeModule *module = g_new0(LatAotV2RuntimeModule, 1);
    if (!source_path || !*source_path ||
        !module ||
        inspect_source(source_path, &expected, &guest_base, &guest_end,
                       exec_ranges, &exec_range_count,
                       error, sizeof(error)) ||
        lat_aot_v2_module_open(module_path, &expected, &module->loaded,
                               error, sizeof(error))) {
        fprintf(stderr, "latx: cannot prepare AOT v2 module: %s\n",
                error[0] ? error : strerror(errno));
        g_free(module);
        return strict ? -1 : 0;
    }
    module->path = g_strdup(module_path);
    module->legacy_fast_cache = true;
    if (register_host_module(module)) {
        fprintf(stderr, "latx: cannot index AOT v2 host module: %s\n",
                strerror(errno));
        return strict ? -1 : 0;
    }
    module->next = runtime_modules;
    runtime_modules = module;
    if (register_module_instance(module, guest_base, guest_base, guest_end,
                                 exec_ranges, exec_range_count,
                                 NULL) ||
        run_lifecycle_stress(module) ||
        prepare_explicit_module_slots(module->loaded.descriptor, guest_base,
                                      env)) {
        fprintf(stderr, "latx: cannot register AOT v2 module: %s\n",
                strerror(errno));
        return strict ? -1 : 0;
    }

    if (getenv("LATX_AOT_V2_REPORT")) {
        const LatAotModuleV2 *descriptor = module->loaded.descriptor;
        size_t tb_entry_size = descriptor->module_flags &
            LAT_AOT_MODULE_COMPACT_TB_TABLE ?
            sizeof(LatAotTbCompactV1) : sizeof(LatAotTbV2);
        size_t count = ((uintptr_t)descriptor->tb_end -
                        (uintptr_t)descriptor->tb_begin) / tb_entry_size;
        fprintf(stderr, "latx: AOT v2 registered module with %zu TBs from %s\n",
                count, module_path);
    }
    return 0;
}

static void set_registry_miss_target(LatcAotV2Target *result,
                                     target_ulong guest_pc, uint32_t cflags,
                                     uint64_t generation,
                                     LatAotV2ModuleStats *stats,
                                     bool track)
{
    *result = (LatcAotV2Target) {
        .context = track ? (stats ? (const void *)stats :
                           (const void *)&tracked_nonfile_miss) : NULL,
        .generation_address = &registry_generation,
        .guest_pc = guest_pc,
        .generation = generation,
        .cflags = cflags,
    };
}

bool latc_aot_v2_note_cached_miss(const LatcAotV2Target *target)
{
    if (!target || !target->context || target->host_address) {
        return false;
    }
    LatAotV2ModuleStats *stats =
        target->context == (const void *)&tracked_nonfile_miss ? NULL :
        (LatAotV2ModuleStats *)target->context;
    note_dispatch_miss(stats, target->guest_pc, target->cflags);
    return false;
}

static void QEMU_NORETURN reject_runtime_miss(target_ulong guest_pc, uint32_t cflags)
{
    fprintf(stderr,
            "latc: strict AOT rejected runtime TB generation at "
            "0x%llx cflags=0x%x file=%d program=%d\n",
            (unsigned long long)guest_pc, cflags,
            latc_aot_v2_is_file_pc(guest_pc), latc_aot_runtime_program_pc(guest_pc));
    _exit(125);
}

bool latc_aot_v2_find_target(CPUState *cpu, target_ulong guest_pc,
                             uint32_t cflags, LatcAotV2Target *result)
{
    if (cached_disable_exec || !latc_aot_v2_mapping_enabled()) {
        return false;
    }
    latc_aot_v2_drop_idle_reader();
    CPUX86State *env = cpu ? cpu->env_ptr : NULL;
    bool code64 = env && (env->hflags & HF_CS64_MASK);
    uint32_t tb_flags = LAT_AOT_TB_PARALLEL | (code64 ? LAT_AOT_TB_CODE64 : 0);
    if (!registry_initialized || !result) {
        trace_lookup_reject("registry-unavailable", guest_pc, cflags, NULL, NULL);
        if (aot_v2_reject_miss) {
            reject_runtime_miss(guest_pc, cflags);
        }
        return false;
    }
    if (aot_v2_collect_only) {
        if (aot_v2_reject_miss) {
            trace_lookup_reject("collect-only", guest_pc, cflags, NULL, NULL);
            reject_runtime_miss(guest_pc, cflags);
        }
        if (getenv("LATX_AOT_V2_TRACE_MISSES") &&
            atomic_fetch_add(&traced_dispatch_misses, 1) < 32) {
            fprintf(stderr,
                    "latx: collect-only miss pid=%d pc=0x%llx "
                    "flags=0x%x\n", getpid(), (unsigned long long)guest_pc,
                    aot_v2_semantic_flags(cflags));
        }
        note_dispatch_miss(NULL, guest_pc, cflags);
        latc_aot_v2_note_jit_key(guest_pc, cflags);
        return false;
    }
    uint64_t inactive_generation = atomic_load_explicit(
        &registry_generation, memory_order_acquire);
    if (!atomic_load_explicit(&active, memory_order_acquire)) {
        bool track = dispatch_miss_tracking;
        LatAotV2ModuleStats *stats = track ? module_stats_for_pc(guest_pc) :
                                           NULL;
        set_registry_miss_target(result, guest_pc, cflags,
                                 inactive_generation, stats, track);
        if (track) {
            note_dispatch_miss(stats, guest_pc, cflags);
        }
        trace_lookup_reject("registry-inactive", guest_pc, cflags, stats, NULL);
        if (aot_v2_reject_miss) {
            reject_runtime_miss(guest_pc, cflags);
        }
        latc_aot_v2_note_jit_key(guest_pc, cflags);
        return false;
    }
    LatAotV2ModuleStats *stats = NULL;
    if (!aot_v2_target_cache) {
        aot_v2_target_cache = g_new0(LatAotV2TargetCacheEntry,
                                     LAT_AOT_V2_TARGET_CACHE_SIZE);
        if (!aot_v2_target_cache) {
            note_dispatch_miss(stats, guest_pc, cflags);
            trace_lookup_reject("target-cache-allocation", guest_pc, cflags, NULL, NULL);
            if (aot_v2_reject_miss) {
                reject_runtime_miss(guest_pc, cflags);
            }
            latc_aot_v2_note_jit_key(guest_pc, cflags);
            return false;
        }
        g_private_set(&target_cache_owner, aot_v2_target_cache);
    }
    uint32_t hash = (uint32_t)((guest_pc ^
        (guest_pc >> LAT_AOT_V2_TARGET_CACHE_BITS) ^ cflags) &
        (LAT_AOT_V2_TARGET_CACHE_SIZE - 1));
    LatAotV2TargetCacheEntry *entry = &aot_v2_target_cache[hash];
    LatAotModuleInstanceV2 *instance = entry->instance;
    bool target_held = false;
    if (entry->guest_pc == guest_pc && entry->cflags == cflags &&
        entry->tb_flags == tb_flags && instance) {
        atomic_fetch_add_explicit(&instance->readers, 1,
                                  memory_order_seq_cst);
        if (atomic_load_explicit(&instance->active, memory_order_acquire) &&
            entry->generation == atomic_load_explicit(
                &instance->generation, memory_order_acquire)) {
            target_held = true;
        } else {
            atomic_fetch_sub_explicit(&instance->readers, 1,
                                      memory_order_seq_cst);
        }
    }
    LatAotTargetV2 target = {0};
    if (!target_held) {
        uint64_t generation;
        for (;;) {
            generation = atomic_load_explicit(&registry_generation,
                                              memory_order_acquire);
            if (!lat_aot_v2_registry_lookup(&registry, guest_pc, tb_flags, &target)) {
                break;
            }
            if (generation != atomic_load_explicit(
                    &registry_generation, memory_order_acquire)) {
                continue;
            }
            bool track = dispatch_miss_tracking;
            if (track) {
                stats = module_stats_for_pc(guest_pc);
            }
            set_registry_miss_target(result, guest_pc, cflags, generation,
                                     stats, track);
            if (track) {
                note_dispatch_miss(stats, guest_pc, cflags);
            }
            trace_lookup_reject("registry-miss", guest_pc, cflags, stats, &target);
            if (aot_v2_reject_miss) {
                reject_runtime_miss(guest_pc, cflags);
            }
            latc_aot_v2_note_jit_key(guest_pc, cflags);
            return false;
        }
        entry->guest_pc = guest_pc;
        entry->cflags = cflags;
        entry->tb_flags = tb_flags;
        entry->generation = target.generation;
        entry->host_address = (const void *)target.host_address;
        entry->instance = target.instance;
        instance = target.instance;
        target_held = true;
    }
    LatAotV2RuntimeInstance *runtime_instance = (void *)instance;
    result->host_address = entry->host_address;
    result->context = instance;
    result->generation_address = &instance->generation;
    result->guest_pc = guest_pc;
    result->generation = entry->generation;
    result->cflags = cflags;
    result->guest_slots_end = runtime_instance->guest_slots +
        LAT_AOT_V2_CONTEXT_GUEST_SLOT_LIMIT;
    result->guest_slot_count = runtime_instance->guest_slot_count;
    result->reader_held = target_held;
    if (!latc_aot_v2_activate_target(cpu, result)) {
        stats = atomic_load_explicit(&runtime_instance->stats, memory_order_acquire);
        if (target_held) {
            atomic_fetch_sub_explicit(&instance->readers, 1,
                                      memory_order_seq_cst);
            result->reader_held = false;
        }
        trace_lookup_reject("activation-failed", guest_pc, cflags, stats, &target);
        note_dispatch_miss(stats, guest_pc, cflags);
        if (aot_v2_reject_miss) {
            reject_runtime_miss(guest_pc, cflags);
        }
        latc_aot_v2_note_jit_key(guest_pc, cflags);
        return false;
    }
#ifdef CONFIG_LATX_FAST_JMPCACHE
    /* PIE and DSO targets keep using the generation-checked AOT v2 cache. */
    bool legacy_fast_cache =
        !lat_aot_cache_path() ||
        (runtime_instance->runtime_module &&
         runtime_instance->runtime_module->legacy_fast_cache);
    if (code64 && legacy_fast_cache && !coverage_window) {
        uint32_t jump_hash = tb_jmp_cache_hash_func(guest_pc);
        CPUArchState *env = (CPUArchState *)cpu->env_ptr;
        FastTB *jump_cache = env->tb_jmp_cache_ptr;
        LatxAotV2FastTB *aot_cache = env->aot_v2_jmp_cache_ptr;
        if (aot_cache) {
            qatomic_set(&aot_cache[jump_hash].ordinary_coverage_counter,
                        coverage_probe.slot ? &coverage_probe.slot->legacy_hits : NULL);
        }
        qatomic_set(&jump_cache[jump_hash].ptr, result->host_address);
        qatomic_set(&jump_cache[jump_hash].pc, guest_pc);
    }
#endif
    return true;
}

static __attribute__((noinline)) bool exec_source_excluded(
    const LatAotV2RuntimeModule *module)
{
    char source[65];
    digest_hex(module->loaded.note.source_sha256, source);
    return (cached_disabled_exec_source && *cached_disabled_exec_source &&
            !strcmp(source, cached_disabled_exec_source)) ||
           (cached_exec_source_only && *cached_exec_source_only &&
            strcmp(source, cached_exec_source_only));
}

void latc_aot_v2_drop_idle_reader(void)
{
    LatAotModuleInstanceV2 *instance = aot_v2_idle_reader();
    if (instance) {
        aot_v2_reader_instance = NULL;
        atomic_fetch_sub_explicit(&instance->readers, 1, memory_order_seq_cst);
    }
}

static bool acquire_dispatch_reader(LatAotModuleInstanceV2 *instance,
                                    bool already_held)
{
    if (!already_held && aot_v2_idle_reader() == instance) {
        /* The retained reader prevents recycling, not invalidation. The
         * caller must still check active, generation and live configuration.
         */
        return true;
    }
    latc_aot_v2_drop_idle_reader();
    if (!already_held) {
        atomic_fetch_add_explicit(&instance->readers, 1, memory_order_seq_cst);
    }
    return false;
}

bool latc_aot_v2_activate_target(CPUState *cpu,
                                 const LatcAotV2Target *target)
{
    LatAotModuleInstanceV2 *instance = (void *)target->context;
    if (!cpu || !instance) {
        return false;
    }
    bool acquired = !target->reader_held;
    bool reused = acquire_dispatch_reader(instance, target->reader_held);
    CPUArchState *env = (CPUArchState *)cpu->env_ptr;
    if (!atomic_load_explicit(&instance->active, memory_order_acquire) ||
        target->generation != atomic_load_explicit(
            &instance->generation, memory_order_acquire)) {
        goto reject;
    }
    LatAotV2RuntimeInstance *runtime = (void *)instance;
    LatAotV2RuntimeModule *module = runtime->runtime_module;
    if (!(env->hflags & HF_CS64_MASK)) {
        goto reject;
    }
    if (cached_disable_exec ||
        (unlikely(cached_filter_exec_source) && module &&
         exec_source_excluded(module))) {
        goto reject;
    }
#ifdef CONFIG_LATX_FAST_JMPCACHE
    latx_aot_v2_fast_jmp_cache_install_slots(cpu, instance, target->generation,
                                            target->guest_slots_end,
                                            target->guest_slot_count);
#else
    if (aot_v2_current_instance != instance) {
        uint64_t count = target->guest_slot_count;
        uint64_t *slots = env->tb_jmp_cache_ptr;
        if (count == 1) {
            slots[-1] = target->guest_slots_end[-1];
        } else if (count) {
            memcpy(slots - count, target->guest_slots_end - count,
                   count * sizeof(uint64_t));
        }
    }
#endif
    aot_v2_current_instance = instance;
    aot_v2_current_generation = target->generation;
    if (!reused) {
        aot_v2_reader_instance = instance;
    }
    aot_v2_execution_active = true;
#ifdef CONFIG_LATX_FAST_JMPCACHE
    qatomic_set(&env->aot_v2_current_context, instance);
    if (env->aot_v2_jmp_cache_ptr && lat_aot_cache_path() && !coverage_window) {
        uint32_t hash = tb_jmp_cache_hash_func(target->guest_pc);
        latx_aot_v2_fast_jmp_cache_add(
            cpu, hash, target->guest_pc, target->host_address,
            target->context, (const uint64_t *)target->generation_address,
            target->generation, target->guest_slots_end,
            target->guest_slot_count);
    }
#endif
    {
        LatAotV2ModuleStats *stats = atomic_load_explicit(
            &runtime->stats, memory_order_acquire);
        _Atomic uint64_t *lookups = stats ? &stats->aot_lookups :
                                            &unattributed_aot_lookups;
        atomic_fetch_add_explicit(lookups, 1, memory_order_relaxed);
    }
    if (unlikely(coverage_window_image)) {
        coverage_c_hit(env);
    }
    return true;

reject:
    if (reused) {
        aot_v2_reader_instance = NULL;
    }
    if (acquired) {
        atomic_fetch_sub_explicit(&instance->readers, 1, memory_order_seq_cst);
    }
    return false;
}

void latc_aot_v2_release_current_execution(CPUState *cpu)
{
    latc_aot_v2_drop_idle_reader();
    LatAotModuleInstanceV2 *instance = aot_v2_execution_instance();
    if (!instance) {
        return;
    }
    atomic_fetch_sub_explicit(&instance->readers, 1,
                              memory_order_seq_cst);
    aot_v2_reader_instance = NULL;
    aot_v2_current_instance = NULL;
    aot_v2_current_generation = 0;
    aot_v2_execution_active = false;
#ifdef CONFIG_LATX_FAST_JMPCACHE
    if (cpu) {
        latx_aot_v2_fast_jmp_cache_set_context(cpu, NULL);
    }
#else
    (void)cpu;
#endif
}

void latc_aot_v2_release_target(CPUState *cpu, LatcAotV2Target *target,
                                bool normal_native_return)
{
    if (unlikely(signal_recovery_pending)) {
        latc_aot_v2_drain_signal_recovery(cpu);
    }
    if (!target || !target->reader_held || !target->context) {
        return;
    }
    LatAotModuleInstanceV2 *instance = (void *)target->context;
    (void)normal_native_return;
    if (aot_v2_execution_instance() == instance) {
        aot_v2_reader_instance = NULL;
        atomic_fetch_sub_explicit(&instance->readers, 1,
                                  memory_order_seq_cst);
    }
    aot_v2_current_instance = NULL;
    aot_v2_current_generation = 0;
    target->reader_held = false;
    aot_v2_execution_active = false;
#ifdef CONFIG_LATX_FAST_JMPCACHE
    if (cpu) {
        CPUArchState *env = cpu->env_ptr;
        qatomic_set(&env->aot_v2_current_context, NULL);
    }
#else
    (void)cpu;
#endif
}

bool latc_aot_v2_contains_host_pc(uintptr_t host_pc)
{
    return atomic_load_explicit(&active, memory_order_acquire) &&
           find_host_module(host_pc);
}

bool latc_aot_v2_diagnose_host_pc(CPUState *cpu, uintptr_t host_pc,
                                  LatcAotV2SignalDiagnostic *diagnostic)
{
    bool test_reader = false;
    bool instance_held = false;
    bool lookup_counted = false;
    const char *miss_reason = NULL;
    uintptr_t searched_pc =
        host_pc >= GETPC_ADJ ? host_pc - GETPC_ADJ : 0;
    LatAotV2RuntimeModule *runtime_module = NULL;
    LatAotModuleInstanceV2 *instance = NULL;
    LatAotModuleInstanceV2 *reported_instance = NULL;
    LatAotV2SignalDebugSnapshot snapshot = {0};
    uint64_t execution_generation = 0;
    bool report = false;

    if (!atomic_load_explicit(&active, memory_order_acquire)) {
        miss_reason = "runtime-inactive";
        goto miss;
    }
    if (!cpu) {
        miss_reason = "cpu-null";
        goto miss;
    }
    if (!diagnostic) {
        miss_reason = "diagnostic-null";
        goto miss;
    }
    if (host_pc < GETPC_ADJ) {
        miss_reason = "host-pc-underflow";
        goto miss;
    }
    atomic_fetch_add(&signal_pc_lookups, 1);
    lookup_counted = true;
    runtime_module = find_host_module(searched_pc);
    if (!runtime_module) {
        miss_reason = "host-module-miss";
        goto miss;
    }
    instance = aot_v2_execution_instance();
    if (!instance) {
        miss_reason = "execution-instance-null";
        goto miss;
    }
    atomic_fetch_add_explicit(&instance->readers, 1,
                              memory_order_seq_cst);
    instance_held = true;
    execution_generation = atomic_load_explicit(
        &instance->generation, memory_order_acquire);
    if (instance->module != &runtime_module->loaded) {
        miss_reason = "execution-module-mismatch";
        goto miss;
    }
    if (signal_invalidation_test) {
        unsigned int expected = LAT_AOT_V2_SIGNAL_TEST_IDLE;
        atomic_store_explicit(&signal_invalidation_test_instance, instance,
                              memory_order_release);
        test_reader = atomic_compare_exchange_strong_explicit(
            &signal_invalidation_test_state, &expected,
            LAT_AOT_V2_SIGNAL_TEST_READER,
            memory_order_acq_rel, memory_order_acquire);
        if (test_reader) {
            for (unsigned int spin = 0; spin < 100000000; spin++) {
                if (atomic_load_explicit(&signal_invalidation_test_state,
                                         memory_order_acquire) ==
                    LAT_AOT_V2_SIGNAL_TEST_WRITER) {
                    break;
                }
                atomic_signal_fence(memory_order_seq_cst);
            }
            if (atomic_load_explicit(&signal_invalidation_test_state,
                                     memory_order_acquire) !=
                LAT_AOT_V2_SIGNAL_TEST_WRITER) {
                miss_reason = "signal-invalidation-test-timeout";
                goto miss;
            }
        }
    }
    const LatAotModuleV2 *module = runtime_module->loaded.descriptor;
    uintptr_t text_begin = (uintptr_t)module->text_begin;
    uint64_t host_offset = searched_pc - text_begin;
    uint64_t map_guest_rva;
    uint64_t map_host_end;
    uint32_t map_flags;
    int32_t map_stack_delta;
    if (module->module_flags & LAT_AOT_MODULE_COMPACT_PC_MAP) {
        const LatAotPcMapCompactV1 *maps =
            (const LatAotPcMapCompactV1 *)module->pc_map_begin;
        size_t count = ((uintptr_t)module->pc_map_end -
                        (uintptr_t)module->pc_map_begin) /
                       sizeof(*maps);
        size_t left = 0;
        size_t right = count;
        while (left < right) {
            size_t middle = left + (right - left) / 2;
            if (maps[middle].host_offset_begin <= host_offset) {
                left = middle + 1;
            } else {
                right = middle;
            }
        }
        if (!left) {
            miss_reason = "pc-map-before-first";
            goto miss;
        }
        const LatAotPcMapCompactV1 *map = &maps[left - 1];
        map_guest_rva = map->guest_rva;
        map_host_end = (uint64_t)map->host_offset_begin + map->host_size;
        map_stack_delta = map->stack_pointer_delta;
        map_flags = LAT_AOT_PC_MAP_DYNAMIC_STATE |
            (map_stack_delta ? LAT_AOT_PC_MAP_STACK_POINTER_DELTA : 0);
    } else {
        size_t count = (size_t)(module->pc_map_end - module->pc_map_begin);
        size_t left = 0;
        size_t right = count;
        while (left < right) {
            size_t middle = left + (right - left) / 2;
            if (module->pc_map_begin[middle].host_offset_begin <=
                host_offset) {
                left = middle + 1;
            } else {
                right = middle;
            }
        }
        if (!left) {
            miss_reason = "pc-map-before-first";
            goto miss;
        }
        const LatAotPcMapV2 *map = &module->pc_map_begin[left - 1];
        map_guest_rva = map->guest_rva;
        map_host_end = map->host_offset_end;
        map_flags = map->flags;
        map_stack_delta = (int32_t)map->state_record_offset;
        if (map_flags & ~(LAT_AOT_PC_MAP_DYNAMIC_STATE |
                          LAT_AOT_PC_MAP_STACK_POINTER_DELTA)) {
            miss_reason = "pc-map-unknown-flags";
            goto miss;
        }
    }
    const uint32_t known_map_flags = LAT_AOT_PC_MAP_DYNAMIC_STATE |
        LAT_AOT_PC_MAP_STACK_POINTER_DELTA;
    const bool has_stack_delta = map_stack_delta != 0;
    if (host_offset >= map_host_end) {
        miss_reason = "pc-map-host-range";
        goto miss;
    }
    if (!(map_flags & LAT_AOT_PC_MAP_DYNAMIC_STATE)) {
        miss_reason = "pc-map-missing-dynamic-state";
        goto miss;
    }
    if (map_flags & ~known_map_flags) {
        miss_reason = "pc-map-unknown-flags";
        goto miss;
    }
    if (!!(map_flags & LAT_AOT_PC_MAP_STACK_POINTER_DELTA) !=
        has_stack_delta) {
        miss_reason = "pc-map-stack-state-mismatch";
        goto miss;
    }
    if (map_guest_rva > UINT64_MAX - instance->guest_load_bias) {
        miss_reason = "guest-rva-overflow";
        goto miss;
    }
    target_ulong guest_pc = instance->guest_load_bias + map_guest_rva;
    if (!execution_generation) {
        miss_reason = "generation-zero";
        goto miss;
    }
    if (guest_pc < instance->guest_begin || guest_pc >= instance->guest_end) {
        miss_reason = "guest-pc-out-of-range";
        goto miss;
    }
    memcpy(diagnostic->source_sha256,
           runtime_module->loaded.note.source_sha256,
           sizeof(diagnostic->source_sha256));
    diagnostic->guest_pc = guest_pc;
    diagnostic->generation = execution_generation;
    diagnostic->guest_begin = instance->guest_begin;
    diagnostic->guest_end = instance->guest_end;
    diagnostic->stack_pointer_delta = has_stack_delta ? map_stack_delta : 0;
    atomic_store(&signal_last_guest_pc, guest_pc);
    atomic_store(&signal_last_generation, execution_generation);
    atomic_store(&signal_last_guest_begin, instance->guest_begin);
    atomic_store(&signal_last_guest_end, instance->guest_end);
    uint64_t source_words[4];
    memcpy(source_words, runtime_module->loaded.note.source_sha256,
           sizeof(source_words));
    for (size_t i = 0; i < 4; i++) {
        atomic_store_explicit(&signal_last_source[i], source_words[i],
                              memory_order_release);
    }
    if (test_reader) {
        atomic_store_explicit(&signal_invalidation_test_state,
                              LAT_AOT_V2_SIGNAL_TEST_DONE,
                              memory_order_release);
    }
    atomic_fetch_add(&signal_pc_hits, 1);
    atomic_fetch_sub_explicit(&instance->readers, 1,
                              memory_order_seq_cst);
    return true;

miss:
    report = signal_diagnostic_enabled();
    reported_instance = instance ? instance : aot_v2_execution_instance();
    if (report) {
        snapshot = capture_signal_debug_snapshot(reported_instance,
                                                 runtime_module);
    }
    if (test_reader) {
        atomic_store_explicit(&signal_invalidation_test_state,
                              LAT_AOT_V2_SIGNAL_TEST_DONE,
                              memory_order_release);
    }
    if (lookup_counted) {
        atomic_fetch_add(&signal_pc_misses, 1);
    }
    if (instance_held) {
        atomic_fetch_sub_explicit(&instance->readers, 1,
                                  memory_order_seq_cst);
    }
    if (report) {
        report_signal_debug_snapshot(
            "diagnose-miss", miss_reason ? miss_reason : "unknown",
            host_pc, searched_pc, instance_held, &snapshot);
    }
    return false;
}

bool latc_aot_v2_restore_state(CPUState *cpu, uintptr_t host_pc)
{
    LatcAotV2SignalDiagnostic diagnostic;

    if (!latc_aot_v2_diagnose_host_pc(cpu, host_pc, &diagnostic)) {
        return false;
    }
    target_ulong data[TARGET_INSN_START_WORDS] = {
        diagnostic.guest_pc,
        CC_OP_DYNAMIC,
    };
    TranslationBlock tb = {
        .pc = data[0],
    };
    restore_state_to_opc(cpu->env_ptr, &tb, data);
#ifdef CONFIG_LATX_OPT_PUSH_POP_TRANS
    ((CPUX86State *)cpu->env_ptr)->regs[R_ESP] +=
        diagnostic.stack_pointer_delta;
#endif
    return true;
}

/*
 * The signal handler only records an AOT host PC.  Module lookup, PC-map
 * diagnosis, state restoration, and invalidation run after returning to the
 * normal execution context in drain_signal_recovery().
 */
bool latc_aot_v2_defer_signal_recovery(CPUState *cpu, uintptr_t host_pc,
                                       target_ulong *guest_pc)
{
    if (!cpu || !guest_pc || !aot_v2_execution_instance()) {
        return false;
    }
    signal_recovery.host_pc = host_pc;
    signal_recovery_pending = 1;
    *guest_pc = 0;
    return true;
}

void latc_aot_v2_drain_signal_recovery(CPUState *cpu)
{
    if (!signal_recovery_pending) {
        return;
    }
    signal_recovery_pending = 0;

    const char *abort_reason = NULL;
    uintptr_t saved_host_pc = signal_recovery.host_pc;
    LatcAotV2SignalDiagnostic diagnostic;
    LatAotModuleInstanceV2 *instance = aot_v2_execution_instance();

    if (!instance) {
        abort_reason = "execution-instance-null";
    } else if (!instance->module) {
        abort_reason = "execution-module-null";
    } else if (saved_host_pc <
               (uintptr_t)instance->module->descriptor->text_begin) {
        abort_reason = "saved-host-pc-before-text";
    } else if (saved_host_pc >=
               (uintptr_t)instance->module->descriptor->text_end) {
        abort_reason = "saved-host-pc-after-text";
    } else if (saved_host_pc > UINTPTR_MAX - GETPC_ADJ) {
        abort_reason = "saved-host-pc-overflow";
    } else if (!latc_aot_v2_diagnose_host_pc(
                   cpu, saved_host_pc + GETPC_ADJ, &diagnostic)) {
        abort_reason = "diagnose-host-pc";
    }

    if (abort_reason) {
        bool report = signal_diagnostic_enabled();
        LatAotV2SignalDebugSnapshot snapshot = {0};
        if (report) {
            LatAotV2RuntimeModule *runtime_module =
                find_host_module(saved_host_pc);
            snapshot = capture_signal_debug_snapshot(instance,
                                                     runtime_module);
        }
        latc_aot_v2_release_current_execution(cpu);
        if (report) {
            report_signal_debug_snapshot(
                "recovery-abort",
                abort_reason ? abort_reason : "unknown",
                saved_host_pc, saved_host_pc, false, &snapshot);
        }
        abort();
    }
    target_ulong data[TARGET_INSN_START_WORDS] = {
        diagnostic.guest_pc,
        CC_OP_DYNAMIC,
    };
    TranslationBlock tb = { .pc = data[0] };
    restore_state_to_opc(cpu->env_ptr, &tb, data);
#ifdef CONFIG_LATX_OPT_PUSH_POP_TRANS
    ((CPUX86State *)cpu->env_ptr)->regs[R_ESP] +=
        diagnostic.stack_pointer_delta;
#endif
    latc_aot_v2_invalidate_range(
        cpu, diagnostic.guest_begin,
        diagnostic.guest_end - diagnostic.guest_begin,
        LATC_AOT_V2_INVALIDATE_CODE_WRITE);
}
static const char *registry_lookup_state_name(LatAotRegistryLookupStateV2 state)
{
    switch (state) {
    case LAT_AOT_REGISTRY_TARGET_FOUND: return "found";
    case LAT_AOT_REGISTRY_NO_INSTANCE: return "no-instance";
    case LAT_AOT_REGISTRY_INACTIVE_INSTANCE: return "inactive-instance";
    case LAT_AOT_REGISTRY_NO_TB: return "no-tb";
    default: return "unknown";
    }
}

static LatAotV2RuntimeInstance *runtime_instance_for(
    const LatAotModuleInstanceV2 *instance)
{
    LatAotV2RuntimeInstance *runtime;
    for (runtime = runtime_instances; runtime; runtime = runtime->next) {
        if (&runtime->instance == instance) return runtime;
    }
    for (runtime = runtime_instances_retired; runtime;
         runtime = runtime->next) {
        if (&runtime->instance == instance) return runtime;
    }
    return NULL;
}

static uint64_t lookup_trace_limit(void)
{
    uint64_t trace_limit = 128;
    const char *limit_value = getenv("LATX_AOT_V2_TRACE_LOOKUP_LIMIT");
    if (limit_value && *limit_value) {
        char *end = NULL;
        unsigned long long parsed = strtoull(limit_value, &end, 0);
        if (end && *end == '\0') {
            trace_limit = parsed;
        }
    }
    return trace_limit;
}

static void trace_lookup_reject(const char *stage, target_ulong guest_pc,
                                uint32_t cflags,
                                LatAotV2ModuleStats *stats,
                                const LatAotTargetV2 *target)
{
    if (!cached_trace_lookup) {
        return;
    }
    uint64_t trace_limit = lookup_trace_limit();
    if (!stats) stats = module_stats_for_pc(guest_pc);
    if (!stats ||
        (trace_limit &&
         atomic_fetch_add(&traced_lookup_rejects, 1) >= trace_limit)) {
        return;
    }
    LatAotModuleInstanceV2 *target_instance = target ? target->instance : NULL;
    LatAotV2RuntimeInstance *runtime = runtime_instance_for(target_instance);
    char source[65] = "none";
    int has_rva = 0;
    uint64_t rva = 0;
    uint64_t begin = 0;
    uint64_t end = 0;
    LatAotV2ModuleState state = LAT_AOT_V2_MODULE_MISSING;
    if (stats) {
        uint64_t base;
        digest_hex(stats->source_sha256, source);
        base = atomic_load_explicit(&stats->source_base, memory_order_acquire);
        begin = atomic_load_explicit(&stats->guest_begin, memory_order_acquire);
        end = atomic_load_explicit(&stats->guest_end, memory_order_acquire);
        state = atomic_load_explicit(&stats->state, memory_order_acquire);
        if (guest_pc >= base) {
            rva = guest_pc - base;
            has_rva = 1;
        }
    }
    if (getenv("LATX_AOT_V2_TRACE_LOOKUP_COMPACT")) {
        char compact[256];
        int length = snprintf(
            compact, sizeof(compact),
            "latx: lookup-miss stage=%s source=%s rva=%s0x%llx "
            "cflags=0x%x file=%d\n",
            stage, source, has_rva ? "" : "na:",
            (unsigned long long)rva, cflags,
            latc_aot_v2_is_file_pc(guest_pc));
        if (length > 0) {
            size_t bytes = MIN((size_t)length, sizeof(compact));
            if (write(STDERR_FILENO, compact, bytes) < 0) {
                return;
            }
        }
        return;
    }
    int target_active = -1;
    uint64_t target_generation = 0;
    uint64_t current_generation = 0;
    const char *module = "none";
    if (target_instance) {
        target_active = atomic_load_explicit(&target_instance->active,
                                             memory_order_acquire);
        target_generation = target ? target->generation : 0;
        current_generation = atomic_load_explicit(&target_instance->generation,
                                                  memory_order_acquire);
    }
    if (runtime && runtime->runtime_module && runtime->runtime_module->path) {
        module = runtime->runtime_module->path;
    }
    fprintf(stderr,
            "latx: AOT v2 lookup trace stage=%s pid=%d tid=%d "
            "pc=0x%llx cflags=0x%x file=%d source=%s rva=%s0x%llx "
            "stats_range=0x%llx-0x%llx stats_state=%s "
            "registry_state=%s overlaps=%zu active_overlaps=%zu "
            "target_instance=%p target_active=%d target_generation=%llu "
            "current_generation=%llu module=%s\n",
            stage, getpid(), qemu_get_thread_id(), (unsigned long long)guest_pc,
            cflags, stats != NULL, source, has_rva ? "" : "na:",
            (unsigned long long)rva, (unsigned long long)begin,
            (unsigned long long)end, module_state_name(state),
            registry_lookup_state_name(target ? target->lookup_state :
                                       LAT_AOT_REGISTRY_NO_INSTANCE),
            target ? target->overlapping_instances : 0,
            target ? target->active_overlapping_instances : 0,
            (void *)target_instance, target_active,
            (unsigned long long)target_generation,
            (unsigned long long)current_generation, module);
}

void latx_debug_report_watch(uintptr_t host_pc)
{
    LatcAotV2SignalDiagnostic diagnostic;
    CPUArchState *env = thread_cpu ? thread_cpu->env_ptr : NULL;
    bool aot = thread_cpu &&
        latc_aot_v2_diagnose_host_pc(thread_cpu, host_pc, &diagnostic);

    fprintf(stderr,
            "latx-debug: watch pid=%d host_pc=0x%llx cpu_eip=0x%llx aot=%d "
            "guest_pc=0x%llx generation=0x%llx guest_range=0x%llx-0x%llx\n",
            getpid(), (unsigned long long)host_pc,
            env ? (unsigned long long)env->eip : 0, aot,
            aot ? (unsigned long long)diagnostic.guest_pc : 0,
            aot ? (unsigned long long)diagnostic.generation : 0,
            aot ? (unsigned long long)diagnostic.guest_begin : 0,
            aot ? (unsigned long long)diagnostic.guest_end : 0);
}
