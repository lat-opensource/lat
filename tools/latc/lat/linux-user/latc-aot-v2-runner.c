#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/rcu.h"
#include "qemu/uuid.h"

#include "qemu.h"
#include "exec/exec-all.h"
#include "exec/tb-context.h"
#include "exec/tb-hash.h"
#ifdef CONFIG_LATX_FAST_JMPCACHE
#include "exec/fasttb.h"
#endif
#include "latc-aot-v2-coverage.h"
#include "latc-aot-v2-runner.h"
#include "latc-bundle-loader.h"
#include "latc-build-id.h"
#include "latcd-client.h"
#include "latcd-protocol.h"
#include "journal-store.h"
#include "auto-config.h"
#include "lat-tb-key-set.h"
#include "lat-file-digest.h"
#include "lat-single-current.h"
#include "lat-translation-config.h"
#include "latx-config.h"
#include "latx-options.h"
#include "guest-elf-map.h"
#include "guest-pe-map.h"
#include "pe-image.h"
#include "module-loader.h"
#include "module-inspect.h"
#include "qemu-def.h"
#include "translate.h"

#include <dlfcn.h>
#include <elf.h>
#include <dlfcn.h>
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
    const LatAotPeConfigV2 *pe_config;
    LatTranslationConfig pe_live_config;
    bool pe_config_header_valid;
    bool pe_live_config_valid;
    bool pe_startup_config_matched;
    bool pe_bounds_identity_valid;
    struct stat pe_bounds_identity;
    struct LatAotV2RuntimeModule *next;
} LatAotV2RuntimeModule;

static uint8_t single_config_digest[32];
static bool single_config_ready;
static GBytes *single_cold_config;
static LatTranslationConfig single_cold_live_config;
static bool single_cold_live_config_valid;

static const LatAotPeConfigV2 *prepare_pe_config(
    LatAotV2RuntimeModule *module)
{
    const LatAotPeConfigV2 *config =
        lat_aot_v2_module_pe_config(&module->loaded);
    /* The loader locates this symbol in a read-only segment of the module. */
    if (config && !memcmp(config->magic, LAT_AOT_V2_PE_CONFIG_MAGIC,
                          sizeof(config->magic)) &&
        config->version == LAT_AOT_V2_PE_CONFIG_VERSION &&
        config->encoded_size && config->encoded_size <= sizeof(config->encoded)) {
        module->pe_config_header_valid = true;
        module->pe_live_config_valid = latx_translation_config_decode_live(
            config->encoded, config->encoded_size, &module->pe_live_config);
        module->pe_startup_config_matched = module->pe_live_config_valid &&
            latx_translation_config_matches_startup(&module->pe_live_config);
    }
    return config;
}

void latc_aot_v2_set_single_config(const uint8_t digest[32], GBytes *encoded)
{
    latx_translation_config_seal_startup();
    memcpy(single_config_digest, digest, sizeof(single_config_digest));
    single_cold_config = encoded ? g_bytes_ref(encoded) : NULL;
    if (encoded) {
        /* The caller just captured and encoded this process's configuration. */
        gsize size;
        const void *bytes = g_bytes_get_data(encoded, &size);
        single_cold_live_config_valid = !lat_translation_config_decode(
            bytes, size, NULL, &single_cold_live_config, NULL, 0);
    }
    single_config_ready = true;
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

typedef enum LatAotV2DispatchKind {
    LAT_AOT_V2_DISPATCH_ELF,
    LAT_AOT_V2_DISPATCH_PE,
    LAT_AOT_V2_DISPATCH_KINDS,
} LatAotV2DispatchKind;

typedef struct LatAotV2ModuleStats {
    uint8_t source_sha256[32];
    _Atomic uint64_t guest_begin;
    _Atomic uint64_t guest_end;
    _Atomic uint64_t source_base;
    _Atomic LatAotV2ModuleState state;
    _Atomic uint64_t aot_lookups[LAT_AOT_V2_DISPATCH_KINDS];
    _Atomic uint64_t last_aot_rva;
    _Atomic uint64_t jit_fallbacks;
    _Atomic uint64_t registration_ns;
    _Atomic size_t live_instances;
    int source_fd;
    bool pe_image;
    bool pe32;
    bool reservation_origin;
    _Atomic bool cold_source_registered;
    GHashTable *jit_tbset;
    GHashTable *pending_tbset;
    GHashTable *committed_tbset;
    uint16_t key_exec_range_count;
    LatGuestElfRangeV2 key_exec_ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];
    char journal_epoch[33];
    uint64_t journal_id;
    uint64_t pe32_image_size;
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
    LatAotV2ModuleStats *stats;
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
static _Atomic uint64_t wine_dispatcher_cached_target;
static _Atomic size_t wine_dispatcher_probe_generation = SIZE_MAX;
static _Atomic size_t module_stats_count;
static _Atomic uint64_t pe_manifest_resync_begin;
static _Atomic uint64_t pe_manifest_resync_end;
static _Atomic int64_t pe_manifest_empty_until;
#define LAT_AOT_V2_PE_MANIFEST_EMPTY_RETRY_US 1000
static bool prepared;
static _Atomic bool active;
_Atomic LatcAotV2DispatchState latc_aot_v2_dispatch_state;
/* Invalidates cached registry misses when module membership changes. */
static _Atomic uint64_t registry_generation = 1;
static const char tracked_nonfile_miss;
static bool registry_initialized;
static bool runtime_bound;
static LatGuestElfTrackerV2 *elf_tracker;
static _Atomic(LatGuestPeTrackerV2 *) pe_tracker;
static pthread_mutex_t elf_tracker_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tbset_lock = PTHREAD_MUTEX_INITIALIZER;
static GHashTable *pe_miss_trace_seen;
static pthread_mutex_t submission_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t submission_control_lock = PTHREAD_MUTEX_INITIALIZER;
#ifdef CONFIG_LOONGARCH_NEW_WORLD
static pthread_cond_t submission_control_cond = PTHREAD_COND_INITIALIZER;
static uint64_t submission_generation;
#endif
static bool submission_thread_started;
static int strict_submission_pid;
static unsigned strict_submission_count;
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
typedef struct LatAotV2PeSourceMapping {
    int fd;
    uint64_t guest_start;
    uint64_t mapping_size;
    uint64_t file_offset;
    uint64_t header_end;
    bool image_view;
    int64_t current_missing_until;
    struct stat file_stat;
    LatGuestPeInfoV2 info;
    struct LatAotV2PeSourceMapping *next;
} LatAotV2PeSourceMapping;

typedef struct LatPeModulePipeline {
    const char *cache;
    uint8_t digest[32];
    pthread_t thread;
    QemuSemaphore gate;
    bool started;
    bool allow_open;
    bool trusted_identity;
    LatAotV2RuntimeModule *module;
    int result;
    int error_number;
    char error[256];
} LatPeModulePipeline;

static void start_pe_pipeline(const struct stat *st, LatPeModulePipeline *pipeline);
static void discard_pe_pipeline(LatPeModulePipeline *pipeline);
static int register_pe_source_with_pipeline(LatAotV2PeSourceMapping *source,
                                            uint32_t cflags,
                                            LatPeModulePipeline *pipeline);

static LatAotV2PeSourceMapping *pe_source_mappings;
static LatAotV2PeSourceMapping *pe32_header_mappings;
static _Atomic bool pe32_headers_pending;
static int register_pe_source_locked(LatAotV2PeSourceMapping *source,
                                     uint32_t cflags);
static bool pe_source_has_active_instance_locked(
    const LatAotV2PeSourceMapping *source);
static void sync_pe_manifest(uint64_t guest_pc, bool filter_pc);
static void promote_pe32_header(uint64_t pc);
static void drain_cold_pe_sources(void);
static void drain_cold_path_marks(void);
static bool mapped_pe_bytes_match(const LatAotV2PeSourceMapping *source);
static bool collect_live_pe_exec_ranges_locked(
    const LatAotV2PeSourceMapping *source, LatAotGuestRangeV2 *ranges,
    size_t capacity, size_t *range_count, const char **reason);
static bool read_mapped_guest_bytes(uint64_t addr, void *buffer, size_t len);
static bool read_pe_runtime_jump_pattern(uint64_t guest_pc, uint64_t *target);
static LatAotV2ModuleStats *pe_stats_for_pc(uint64_t guest_pc,
                                            bool verify_mapping);
static LatAotV2ModuleStats *live_pe_stats_for_pc(uint64_t guest_pc);
static LatAotV2ModuleStats *non_pe_module_stats_for_pc(uint64_t guest_pc);
static void trace_generated_file_tb_with_stats(LatAotV2ModuleStats *stats,
                                               target_ulong guest_pc,
                                               uint32_t cflags);
static __thread LatAotModuleInstanceV2 *aot_v2_current_instance;
static __thread uint64_t aot_v2_current_generation;
static __thread bool aot_v2_execution_active;
/* A retained reader is idle unless generated code is executing. */
static __thread LatAotModuleInstanceV2 *aot_v2_reader_instance;
static bool reuse_read_only_dispatch_reader;
static bool read_only_mapping_enabled;
static bool count_dispatch_lookups;

static inline LatAotModuleInstanceV2 *aot_v2_execution_instance(void)
{
    return aot_v2_execution_active ? aot_v2_reader_instance : NULL;
}

static inline LatAotModuleInstanceV2 *aot_v2_idle_reader(void)
{
    return aot_v2_execution_active ? NULL : aot_v2_reader_instance;
}
static __thread LatAotV2TargetCacheEntry *aot_v2_target_cache;
static _Atomic uint64_t unattributed_aot_lookups[LAT_AOT_V2_DISPATCH_KINDS];
static uint64_t inherited_pe_aot_lookups;
static _Atomic uint64_t traced_lookup_rejects;
static _Atomic uint64_t traced_pe_hits;
static uint64_t lookup_trace_limit(void);
static void trace_lookup_reject(const char *stage, target_ulong guest_pc,
                                uint32_t cflags,
                                LatAotV2ModuleStats *stats,
                                const LatAotTargetV2 *target);
static _Atomic uint64_t file_dispatch_misses;
static _Atomic uint64_t nonfile_dispatch_misses;
static _Atomic uint64_t pe_dispatch_misses;
static _Atomic uint64_t pe_patch_dispatches;
static _Atomic uint64_t pe_source_hashes;
static _Atomic uint64_t pe_source_hash_bytes;
static _Atomic uint64_t pe_source_hash_reuses;
static _Atomic uint64_t pe_source_identity_hits;
static _Atomic uint64_t native_module_identity_hits;
static _Atomic uint64_t pe_source_header_rejects;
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
static _Atomic int dispatch_miss_tracking = -1;
static _Atomic uint64_t compiler_submissions;
static _Atomic uint64_t compiler_submission_failures;
static _Atomic uint64_t source_registrations;
static _Atomic uint64_t source_registration_failures;
static _Atomic uint64_t compiler_submission_duplicates;
static _Atomic uint64_t compiler_submission_throttled;
static _Atomic uint64_t compiler_request_sequence;
static _Atomic uint64_t precompile_requests;
static _Atomic uint64_t precompile_successes;
static _Atomic uint64_t precompile_failures;
static _Atomic uint64_t precompile_request_sequence;
static bool aot_v2_strict;
static bool aot_v2_reject_miss;
/* Collect keys without loading provisional modules into the live process. */
static bool aot_v2_collect_only;
static bool key_journal_enabled;
static bool key_bitmap_enabled;
static bool deferred_keys;
static GHashTable *deferred_bitmaps;
static bool pe_source_only_cold;
static bool cold_path_marks;
static char *auto_pe_manifest_env;
static const char *auto_pe_manifest_path;
static pid_t auto_pe_manifest_owner;
static _Atomic bool auto_pe_manifest_opened;
static GHashTable *cold_marked_paths;
static GQueue cold_pending_paths = G_QUEUE_INIT;
static _Atomic bool pending_cold_pe_sources;
static _Atomic uint64_t bitmap_commits;
static int key_journal_config_fd = -1;
static GBytes *pe_submission_config;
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
static size_t protected_object_count;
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
    if (key_bitmap_enabled || lat_aot_read_only() || !latc_aot_v2_mapping_enabled() ||
        (lat_aot_single_generation_cold() && !single_cold_config)) return;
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
    if (lat_aot_single_generation_cold()) session_ensure_attached();
    if (!session_heartbeat_deferred()) {
        session_start_heartbeat_thread();
    }
}

void latc_aot_v2_session_detach(void)
{
    int64_t detach_started_at_us = g_get_monotonic_time();
    if (cold_path_marks) latc_aot_v2_drain_mmaps();
#ifndef CONFIG_LOONGARCH_NEW_WORLD
    submit_runtime_tbsets();
#endif
    if (atomic_load_explicit(&auto_pe_manifest_opened, memory_order_acquire) &&
        auto_pe_manifest_owner == getpid()) {
        unlink(auto_pe_manifest_path);
    }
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

static bool single_env_reserved(const char *entry)
{
    return g_str_has_prefix(entry, "LATX_AOT_V2=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_CACHE_DIR=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_LATCD_SOCKET=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_MODULE=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_KEY_BITMAP=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_DEFERRED_KEYS=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_SINGLE_GEN_READ_ONLY=") ||
           g_str_has_prefix(entry, "LATX_AOT_V2_SINGLE_GEN_COLD=");
}

static bool coverage_env_reserved(const char *entry)
{
    return g_str_has_prefix(entry, LATC_COVERAGE_ENV "=") ||
           g_str_has_prefix(entry, LATC_COVERAGE_PREVIOUS_ENV "=");
}

char **latc_aot_v2_prepare_exec_env(char **envp)
{
    bool warm = lat_aot_read_only(), cold = lat_aot_single_generation_cold();
    bool session = !warm && atomic_load_explicit(&session_active, memory_order_acquire);
    if (!warm && !cold && !deferred_keys && !session && !coverage_window_path &&
        !auto_pe_manifest_env) {
        return envp;
    }
    size_t count = 0;
    while (envp && envp[count]) count++;
    char **prepared = g_new0(char *, count + (warm || cold || deferred_keys ? 10 : 5) +
                             (coverage_window_path ? 2 : 0));
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        if (((warm || cold || deferred_keys) && single_env_reserved(envp[i])) ||
            coverage_env_reserved(envp[i]) ||
            session_env_reserved(envp[i]) ||
            (auto_pe_manifest_env && !strcmp(envp[i], auto_pe_manifest_env))) continue;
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
        prepared[used++] = g_strdup_printf("LATX_AOT_V2_CACHE_DIR=%s", lat_aot_cache_path());
    } else if (warm || cold) {
        prepared[used++] = g_strdup("LATX_AOT_V2=1");
        prepared[used++] = g_strdup_printf("LATX_AOT_V2_CACHE_DIR=%s", lat_aot_cache_path());
        if (warm || !lat_aot_single_generation_live()) {
            prepared[used++] = g_strdup(warm ? "LATX_AOT_V2_SINGLE_GEN_READ_ONLY=1" :
                                             "LATX_AOT_V2_SINGLE_GEN_COLD=1");
        }
        if (cold) {
            prepared[used++] = g_strdup_printf("LATX_AOT_V2_LATCD_SOCKET=%s", lat_aot_socket_path());
            if (key_bitmap_enabled) prepared[used++] = g_strdup("LATX_AOT_V2_KEY_BITMAP=1");
        }
    }
    if (!session) return prepared;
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
    prepared[used] = NULL;
    return prepared;
}

void latc_aot_v2_release_exec_env(char **original, char **prepared)
{
    if (!prepared || prepared == original) return;
    for (size_t i = 0; prepared[i]; i++) {
        if (((lat_aot_read_only() || lat_aot_single_generation_cold() || deferred_keys) &&
             single_env_reserved(prepared[i])) || session_env_reserved(prepared[i]) ||
            coverage_env_reserved(prepared[i])) {
            g_free(prepared[i]);
        }
    }
    g_free(prepared);
}

static bool add_protected_object_locked(const struct stat *st)
{
    for (size_t i = 0; i < protected_object_count; i++) {
        if (protected_objects[i].device == st->st_dev &&
            protected_objects[i].inode == st->st_ino) {
            return true;
        }
    }
    if (protected_object_count == LAT_AOT_V2_PROTECTED_OBJECT_LIMIT) {
        return false;
    }
    protected_objects[protected_object_count++] =
        (LatAotV2ProtectedObject){ .device = st->st_dev, .inode = st->st_ino };
    return true;
}

static bool protected_object_locked(const struct stat *st)
{
    for (size_t i = 0; i < protected_object_count; i++) {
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

    if (!host_path || !*host_path) return false;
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

    if (host_fd < 0 || fstat(host_fd, &st)) return false;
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
static const char *cached_trace_lookup_source;
static const char *cached_trace_wine_dispatcher;
static const char *cached_disabled_exec_source;
static const char *cached_exec_source_only;
static bool cached_disable_exec;
static const char *cached_pe_manifest;
static bool cached_trace_jit_generated;
static bool cached_disable_jrra_stack;
static bool cached_trace_lookup;
static bool cached_trace_pe_entry;
static bool cached_trace_dispatch_misses;
static bool cached_filter_exec_source;
static bool trusted_cache_identities;

const char *latc_aot_v2_auto_pe_manifest_env(const char *exec_path)
{
    if ((!lat_aot_read_only() && !lat_aot_single_generation_live()) ||
        cached_pe_manifest) {
        return NULL;
    }

    const char *name = strrchr(exec_path, '/');
    name = name ? name + 1 : exec_path;
    if (strcmp(name, "wine") && strcmp(name, "wine64") &&
        strcmp(name, "wine-preloader") && strcmp(name, "wine64-preloader")) {
        return NULL;
    }

    const char *cache = lat_aot_cache_path();
    struct stat st;
    if (!cache || lstat(cache, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0022)) {
        return NULL;
    }

    /* Give each Wine exec a fresh sidecar; never replay addresses from disk. */
    QemuUUID uuid;
    char uuid_string[UUID_FMT_LEN + 1];
    qemu_uuid_generate(&uuid);
    qemu_uuid_unparse(&uuid, uuid_string);
    auto_pe_manifest_owner = getpid();
    g_autofree char *filename = g_strdup_printf("pe-map-%d-%s.manifest",
                                                auto_pe_manifest_owner, uuid_string);
    g_autofree char *path = g_build_filename(cache, filename, NULL);
    if (strlen(path) >= PATH_MAX) {
        return NULL;
    }
    auto_pe_manifest_env = g_strdup_printf(LATX_AOT_V2_PE_MANIFEST_ENV "=%s", path);
    auto_pe_manifest_path = auto_pe_manifest_env + sizeof(LATX_AOT_V2_PE_MANIFEST_ENV);
    return auto_pe_manifest_env;
}

void latc_aot_v2_note_pe_manifest_open(const char *path)
{
    if (auto_pe_manifest_path &&
        !atomic_load_explicit(&auto_pe_manifest_opened, memory_order_relaxed) &&
        !strcmp(path, auto_pe_manifest_path)) {
        atomic_store_explicit(&auto_pe_manifest_opened, true, memory_order_release);
    }
}

static const char *pe_manifest_path(void)
{
    if (auto_pe_manifest_path) {
        return atomic_load_explicit(&auto_pe_manifest_opened, memory_order_acquire) ?
            auto_pe_manifest_path : NULL;
    }
    return cached_pe_manifest;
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
    const char *trusted_identities = getenv("LATX_AOT_V2_TRUSTED_CACHE_IDENTITIES");
    trusted_cache_identities = lat_aot_read_only() &&
        (!trusted_identities || !strcmp(trusted_identities, "1"));
    reuse_read_only_dispatch_reader = lat_aot_read_only();
    read_only_mapping_enabled = reuse_read_only_dispatch_reader &&
                                latc_aot_v2_mapping_enabled();
    count_dispatch_lookups = !read_only_mapping_enabled ||
        getenv("LATX_AOT_V2_REPORT") || getenv("LATX_AOT_V2_STATS_OUT");
    cached_trace_dispatch_misses = getenv("LATX_AOT_V2_TRACE_MISSES") != NULL;
    cached_disable_jrra_stack = getenv("LATX_AOT_V2_DISABLE_JRRA_STACK") != NULL;
    if (cached_disable_jrra_stack) {
        option_jr_ra_stack = 0;
    }
    aot_v2_strict = getenv("LATX_AOT_V2_STRICT") != NULL;
    aot_v2_reject_miss = getenv("LATC_STRICT_AOT") != NULL;
    const char *collect_only = getenv("LATX_AOT_V2_COLLECT_ONLY");
    aot_v2_collect_only = collect_only && *collect_only;
    key_journal_enabled = !lat_aot_read_only() &&
                          !lat_aot_single_generation_cold() &&
                          getenv("LATX_AOT_V2_KEY_JOURNAL") != NULL;
    const char *deferred = getenv("LATX_AOT_V2_DEFERRED_KEYS");
    deferred_keys = deferred ? lat_aot_cache_path() && !strcmp(deferred, "1") :
        lat_aot_deferred_cache();
    key_bitmap_enabled = deferred_keys || (lat_aot_single_generation_cold() &&
                         !g_strcmp0(getenv("LATX_AOT_V2_KEY_BITMAP"), "1"));
    pe_source_only_cold = lat_aot_single_generation_cold() && !key_bitmap_enabled &&
                          !getenv("LATX_AOT_V2_COLLECT_PE_ONLY");
    cold_path_marks = pe_source_only_cold && !lat_aot_single_generation_live() &&
        !aot_v2_strict && !aot_v2_reject_miss &&
        !getenv("LATC_STRICT_FILE_AOT") && !getenv("LATX_AOT_V2_PRECOMPILE") &&
        g_strcmp0(getenv("LATX_AOT_V2_COLD_PATH_MARKS"), "0") != 0;
    cached_trace_tb_pc = getenv("LATC_TRACE_TB_PC");
    cached_trace_tb_mask = getenv("LATC_TRACE_TB_MASK");
    cached_trace_key = getenv("LATC_TRACE_KEY");
    cached_trace_lookup = getenv("LATX_AOT_V2_TRACE_LOOKUP") != NULL;
    cached_trace_lookup_source = getenv("LATX_AOT_V2_TRACE_LOOKUP_SOURCE");
    cached_trace_wine_dispatcher = getenv("LATX_AOT_V2_TRACE_WINE_DISPATCHER");
    cached_disabled_exec_source = getenv("LATX_AOT_V2_DISABLE_EXEC_SOURCE");
    cached_exec_source_only = getenv("LATX_AOT_V2_EXEC_SOURCE_ONLY");
    cached_disable_exec = getenv("LATX_AOT_V2_DISABLE_EXEC") != NULL;
    cached_filter_exec_source =
        (cached_disabled_exec_source && *cached_disabled_exec_source) ||
        (cached_exec_source_only && *cached_exec_source_only);
    cached_trace_pe_entry = cached_trace_lookup ||
        (cached_trace_lookup_source && *cached_trace_lookup_source) ||
        (cached_trace_tb_pc && *cached_trace_tb_pc) || cached_trace_key;
    cached_pe_manifest = lat_aot_single_generation_cold() &&
        !lat_aot_single_generation_live() ? NULL : getenv(LATX_AOT_V2_PE_MANIFEST_ENV);
    const char *trace_jit = getenv("LATX_AOT_V2_TRACE_JIT_GENERATED");
    cached_trace_jit_generated = trace_jit && !strcmp(trace_jit, "1");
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
    if (key_bitmap_enabled || lat_aot_read_only() || lat_aot_single_generation_cold() ||
        !latc_aot_v2_mapping_enabled() ||
        aot_v2_strict || aot_v2_reject_miss ||
        (getenv("LATC_STRICT_FILE_AOT") && !getenv("LATC_STRICT_AOT_COLLECT")) ||
        (getenv("LATC_STRICT_AOT_COLLECT") &&
         getenv("LATC_STRICT_AOT_COLLECT_NO_SUBMIT"))) {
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
    /* Guest path and fd checks can race with fork, even in offline mode. */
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
    atomic_store_explicit(&pe_manifest_empty_until, 0, memory_order_relaxed);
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
    aot_v2_target_cache = NULL;
    signal_recovery_pending = 0;
    atomic_store_explicit(&pe_source_hashes, 0, memory_order_relaxed);
    atomic_store_explicit(&pe_source_hash_bytes, 0, memory_order_relaxed);
    atomic_store_explicit(&pe_source_hash_reuses, 0, memory_order_relaxed);
    atomic_store_explicit(&pe_source_identity_hits, 0, memory_order_relaxed);
    atomic_store_explicit(&native_module_identity_hits, 0, memory_order_relaxed);
    atomic_store_explicit(&pe_source_header_rejects, 0, memory_order_relaxed);
    /* Mappings are inherited, but the child's coverage starts at fork. */
    atomic_store(&unattributed_aot_lookups[LAT_AOT_V2_DISPATCH_ELF], 0);
    /* The legacy PE aggregate, unlike total hits, includes inherited hits. */
    inherited_pe_aot_lookups += atomic_exchange_explicit(
        &unattributed_aot_lookups[LAT_AOT_V2_DISPATCH_PE], 0,
        memory_order_relaxed);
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
        atomic_store(&stats->aot_lookups[LAT_AOT_V2_DISPATCH_ELF], 0);
        inherited_pe_aot_lookups += atomic_exchange_explicit(
            &stats->aot_lookups[LAT_AOT_V2_DISPATCH_PE], 0,
            memory_order_relaxed);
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
static int verify_initial_exec_reservation(int fd,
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

static const char *module_state_name(LatAotV2ModuleState state)
{
    switch (state) {
    case LAT_AOT_V2_MODULE_REGISTERED: return "registered";
    case LAT_AOT_V2_MODULE_INACTIVE: return "inactive";
    case LAT_AOT_V2_MODULE_REJECTED: return "rejected";
    default: return "missing";
    }
}

static const char *invalidation_reason_name(LatcAotV2InvalidationReason reason)
{
    switch (reason) {
    case LATC_AOT_V2_INVALIDATE_UNMAP: return "unmap";
    case LATC_AOT_V2_INVALIDATE_MAP_FIXED: return "map-fixed";
    case LATC_AOT_V2_INVALIDATE_PROTECTION: return "protection";
    case LATC_AOT_V2_INVALIDATE_CODE_WRITE: return "code-write";
    default: return "unknown";
    }
}

static char *expand_stats_pid_path(const char *pattern)
{
    GString *path = g_string_new(NULL);

    for (const char *cursor = pattern; *cursor; cursor++) {
        if (cursor[0] == '%' && cursor[1] == 'p') {
            g_string_append_printf(path, "%ld", (long)getpid());
            cursor++;
        } else {
            g_string_append_c(path, *cursor);
        }
    }
    return g_string_free(path, false);
}

typedef struct LatAotV2LookupTotals {
    uint64_t direct;
    uint64_t pe;
} LatAotV2LookupTotals;

static LatAotV2LookupTotals aot_lookup_totals(void)
{
    uint64_t elf = atomic_load_explicit(
        &unattributed_aot_lookups[LAT_AOT_V2_DISPATCH_ELF], memory_order_relaxed);
    uint64_t pe = atomic_load_explicit(
        &unattributed_aot_lookups[LAT_AOT_V2_DISPATCH_PE], memory_order_relaxed);
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats; stats = stats->next) {
        elf += atomic_load_explicit(&stats->aot_lookups[LAT_AOT_V2_DISPATCH_ELF],
                                    memory_order_relaxed);
        pe += atomic_load_explicit(&stats->aot_lookups[LAT_AOT_V2_DISPATCH_PE],
                                   memory_order_relaxed);
    }
    return (LatAotV2LookupTotals){ elf + pe, inherited_pe_aot_lookups + pe };
}

static void write_stats_snapshot(void)
{
    const char *pattern = getenv("LATX_AOT_V2_STATS_OUT");
    if (!pattern || !*pattern) return;
    char *path = expand_stats_pid_path(pattern);
    FILE *stats = fopen(path, "w");
    if (!stats) {
        g_free(path);
        return;
    }
    LatAotV2LookupTotals lookups = aot_lookup_totals();
    fprintf(stats,
            "{\"pid\":%ld,\"direct_targets\":%llu,"
            "\"file_dispatch_misses\":%llu,"
            "\"nonfile_dispatch_misses\":%llu,"
            "\"compiler_submissions\":%llu,"
            "\"compiler_submission_failures\":%llu,"
            "\"compiler_submission_duplicates\":%llu,"
            "\"compiler_submission_throttled\":%llu,"
            "\"invalidated_instances\":%llu,"
            "\"revalidated_instances\":%llu,"
            "\"revalidation_failures\":%llu,"
            "\"module_stats\":%zu,\"pe_dispatch_misses\":%llu,"
            "\"pe_aot_lookups\":%llu,\"pe_patch_dispatches\":%llu}\n",
            (long)getpid(),
            (unsigned long long)lookups.direct,
            (unsigned long long)atomic_load(&file_dispatch_misses),
            (unsigned long long)atomic_load(&nonfile_dispatch_misses),
            (unsigned long long)atomic_load(&compiler_submissions),
            (unsigned long long)atomic_load(
                &compiler_submission_failures),
            (unsigned long long)atomic_load(
                &compiler_submission_duplicates),
            (unsigned long long)atomic_load(
                &compiler_submission_throttled),
            (unsigned long long)atomic_load(&invalidated_instances),
            (unsigned long long)atomic_load(&revalidated_instances),
            (unsigned long long)atomic_load(&revalidation_failures),
            atomic_load_explicit(&module_stats_count, memory_order_acquire),
            (unsigned long long)atomic_load(&pe_dispatch_misses),
            (unsigned long long)lookups.pe,
            (unsigned long long)atomic_load(&pe_patch_dispatches));
    fclose(stats);
    g_free(path);
}

void latc_aot_v2_report_coverage(bool before_exec)
{
    if (!getenv("LATX_AOT_V2_REPORT")) return;
    uint64_t image = atomic_load(&coverage_image_id);
    if (!image) {
        uint64_t now = g_get_monotonic_time();
        if (atomic_compare_exchange_strong(&coverage_image_id, &image, now)) {
            image = now;
        }
    }
    uint64_t sequence = atomic_fetch_add(&coverage_snapshot_sequence, 1) + 1;
    uint64_t pe_misses = atomic_load(&pe_dispatch_misses);
    LatAotV2LookupTotals lookups = aot_lookup_totals();
    /* Exec success never returns; a later snapshot supersedes a failed exec. */
    fprintf(stderr, "latx: AOT v2 coverage pid=%ld image=%" PRIu64
            " sequence=%" PRIu64 " event=%s hits=%" PRIu64
            " file_misses=%" PRIu64 " unattributed_file_misses=%" PRIu64
            " anonymous_misses=%" PRIu64 " unknown_misses=%" PRIu64
            " pe_hits=%" PRIu64 " pe_misses=%" PRIu64
            " invalidation_protection=%" PRIu64 " invalidation_code_write=%" PRIu64
            " revalidation_changed_code=%" PRIu64 "\n",
            (long)getpid(), image, sequence, before_exec ? "exec-attempt" : "exit",
            lookups.direct,
            atomic_load(&file_dispatch_misses) + pe_misses,
            atomic_load(&unattributed_file_dispatch_misses),
            atomic_load(&anonymous_dispatch_misses), atomic_load(&unknown_dispatch_misses),
            lookups.pe, pe_misses,
            atomic_load(&invalidation_reasons[LATC_AOT_V2_INVALIDATE_PROTECTION]),
            atomic_load(&invalidation_reasons[LATC_AOT_V2_INVALIDATE_CODE_WRITE]),
            atomic_load(&revalidation_changed_code));
}

void latc_aot_v2_report_stats(void)
{
    static _Atomic bool reported;
    if (atomic_exchange(&reported, true)) {
        return;
    }
    latc_bundle_flush_stats();
    if (cold_path_marks) latc_aot_v2_drain_mmaps();
    else drain_cold_pe_sources();
    submit_runtime_tbsets();
    write_stats_snapshot();
    if (!getenv("LATX_AOT_V2_REPORT")) return;
    uint64_t pe_hashes = atomic_load_explicit(&pe_source_hashes, memory_order_relaxed);
    uint64_t pe_reuses = atomic_load_explicit(&pe_source_hash_reuses, memory_order_relaxed);
    uint64_t pe_rejects = atomic_load_explicit(&pe_source_header_rejects, memory_order_relaxed);
    if (pe_hashes || pe_reuses || pe_rejects) {
        fprintf(stderr, "latx: AOT v2 PE identity stats pid=%ld hashes=%" PRIu64
                " hash_bytes=%" PRIu64 " reused=%" PRIu64 " header_rejected=%" PRIu64 "\n",
                (long)getpid(), pe_hashes,
                atomic_load_explicit(&pe_source_hash_bytes, memory_order_relaxed),
                pe_reuses, pe_rejects);
    }
    if (trusted_cache_identities) {
        fprintf(stderr, "latx: AOT v2 trusted PE source identity hits pid=%ld count=%" PRIu64 "\n",
                (long)getpid(), atomic_load_explicit(&pe_source_identity_hits,
                                                    memory_order_relaxed));
        fprintf(stderr, "latx: AOT v2 trusted native module identity hits pid=%ld count=%" PRIu64 "\n",
                (long)getpid(), atomic_load_explicit(&native_module_identity_hits,
                                                    memory_order_relaxed));
    }
    if (key_bitmap_enabled) {
        fprintf(stderr, "latx: AOT v2 bitmap stats pid=%d new_keys=%llu\n", getpid(),
                (unsigned long long)atomic_load_explicit(&bitmap_commits, memory_order_relaxed));
    }
    latc_aot_v2_report_coverage(false);
    LatAotRegistryCountsV2 registry_counts = {0};
    if (registry_initialized) {
        pthread_mutex_lock(&elf_tracker_lock);
        recycle_retired_instances_locked();
        reclaim_host_module_snapshots();
        pthread_mutex_unlock(&elf_tracker_lock);
        lat_aot_v2_registry_counts(&registry, &registry_counts);
    }
    LatAotV2LookupTotals lookups = aot_lookup_totals();
    fprintf(stderr,
            "latx: AOT v2 runtime stats direct_targets=%llu "
            "compat_tb_allocations=0 file_dispatch_misses=%llu "
            "nonfile_dispatch_misses=%llu compiler_submissions=%llu "
            "compiler_submission_failures=%llu "
            "compiler_submission_duplicates=%llu "
            "compiler_submission_throttled=%llu "
            "source_registrations=%llu source_registration_failures=%llu "
            "precompile_requests=%llu precompile_successes=%llu "
            "precompile_failures=%llu "
            "invalidated_instances=%llu invalidated_exec_ranges=%llu "
            "revalidated_instances=%llu revalidation_failures=%llu "
            "invalidation_unmap=%llu "
            "invalidation_map_fixed=%llu invalidation_protection=%llu "
            "invalidation_code_write=%llu signal_pc_lookups=%llu "
            "signal_pc_hits=%llu signal_pc_misses=%llu "
            "signal_invalidation_overlaps=%llu "
            "instance_live=%zu instance_retired=%zu instance_free=%zu "
            "instance_allocated=%zu registry_retired=%zu "
            "host_index_retired=%zu module_stats=%zu host_features=0x%llx "
            "pe_dispatch_misses=%llu pe_aot_lookups=%llu "
            "pe_patch_dispatches=%llu\n",
            (unsigned long long)lookups.direct,
            (unsigned long long)atomic_load(&file_dispatch_misses),
            (unsigned long long)atomic_load(&nonfile_dispatch_misses),
            (unsigned long long)atomic_load(&compiler_submissions),
            (unsigned long long)atomic_load(&compiler_submission_failures),
            (unsigned long long)atomic_load(&compiler_submission_duplicates),
            (unsigned long long)atomic_load(&compiler_submission_throttled),
            (unsigned long long)atomic_load(&source_registrations),
            (unsigned long long)atomic_load(&source_registration_failures),
            (unsigned long long)atomic_load(&precompile_requests),
            (unsigned long long)atomic_load(&precompile_successes),
            (unsigned long long)atomic_load(&precompile_failures),
            (unsigned long long)atomic_load(&invalidated_instances),
            (unsigned long long)atomic_load(&invalidated_exec_ranges),
            (unsigned long long)atomic_load(&revalidated_instances),
            (unsigned long long)atomic_load(&revalidation_failures),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_UNMAP]),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_MAP_FIXED]),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_PROTECTION]),
            (unsigned long long)atomic_load(
                &invalidation_reasons[LATC_AOT_V2_INVALIDATE_CODE_WRITE]),
            (unsigned long long)atomic_load(&signal_pc_lookups),
            (unsigned long long)atomic_load(&signal_pc_hits),
            (unsigned long long)atomic_load(&signal_pc_misses),
            (unsigned long long)atomic_load(&signal_invalidation_overlaps),
            atomic_load_explicit(&runtime_instance_live_count,
                                 memory_order_acquire),
            atomic_load_explicit(&runtime_instance_retired_count,
                                 memory_order_acquire),
            atomic_load_explicit(&runtime_instance_free_count,
                                 memory_order_acquire),
            atomic_load_explicit(&runtime_instance_allocated_count,
                                 memory_order_acquire),
            registry_counts.retired_snapshots,
            atomic_load_explicit(&host_modules_retired_count,
                                 memory_order_acquire),
            atomic_load_explicit(&module_stats_count,
                                 memory_order_acquire),
            (unsigned long long)available_aot_features(),
            (unsigned long long)atomic_load(&pe_dispatch_misses),
            (unsigned long long)lookups.pe,
            (unsigned long long)atomic_load(&pe_patch_dispatches));
    if (atomic_load_explicit(&signal_last_generation,
                             memory_order_acquire)) {
        char source[65];
        uint64_t source_words[4];
        for (size_t i = 0; i < 4; i++) {
            source_words[i] = atomic_load_explicit(&signal_last_source[i],
                                                   memory_order_acquire);
        }
        digest_hex((const uint8_t *)source_words, source);
        fprintf(stderr,
                "latx: AOT v2 signal diagnostic source=%s generation=%llu "
                "guest_pc=0x%llx range=0x%llx-0x%llx\n",
                source,
                (unsigned long long)atomic_load(&signal_last_generation),
                (unsigned long long)atomic_load(&signal_last_guest_pc),
                (unsigned long long)atomic_load(&signal_last_guest_begin),
                (unsigned long long)atomic_load(&signal_last_guest_end));
    }
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        char source[65];
        digest_hex(stats->source_sha256, source);
        fprintf(stderr,
                "latx: AOT v2 module stats pid=%d source=%s "
                "range=0x%llx-0x%llx "
                "module=%s aot_lookups=%llu last_aot_rva=0x%llx "
                "jit_fallbacks=%llu "
                "registration_ns=%llu\n",
                getpid(), source,
                (unsigned long long)atomic_load(&stats->guest_begin),
                (unsigned long long)atomic_load(&stats->guest_end),
                module_state_name(atomic_load(&stats->state)),
                (unsigned long long)(atomic_load_explicit(
                    &stats->aot_lookups[LAT_AOT_V2_DISPATCH_ELF], memory_order_relaxed) +
                    atomic_load_explicit(
                    &stats->aot_lookups[LAT_AOT_V2_DISPATCH_PE], memory_order_relaxed)),
                (unsigned long long)atomic_load(&stats->last_aot_rva),
                (unsigned long long)atomic_load(&stats->jit_fallbacks),
                (unsigned long long)atomic_load(&stats->registration_ns));
    }
}

void latc_aot_v2_flush_pending_keys(void)
{
    drain_cold_pe_sources();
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
    for (LatAotV2PeSourceMapping *source = pe_source_mappings; source;
         source = source->next) {
        if (relocate_source_fd(&source->fd, fd)) {
            result = -1;
            goto out;
        }
    }
    for (LatAotV2PeSourceMapping *source = pe32_header_mappings; source;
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
    if (!lat_aot_single_generation_cold()) {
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

static LatAotV2ModuleStats *add_pe_module_stats(
    const LatAotV2PeSourceMapping *source)
{
    const LatGuestPeInfoV2 *info = &source->info;
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        if (!memcmp(stats->source_sha256, info->source_sha256,
                    sizeof(stats->source_sha256)) &&
            atomic_load_explicit(&stats->source_base,
                                 memory_order_acquire) == info->guest_base) {
            return stats;
        }
    }
    LatAotV2ModuleStats *stats = g_new0(LatAotV2ModuleStats, 1);
    if (!stats) return NULL;
    stats->source_fd = fcntl(source->fd, F_DUPFD_CLOEXEC, 3);
    stats->pe_image = true;
    stats->pe32 = info->machine == LAT_PE_MACHINE_I386;
    stats->pe32_image_size = stats->pe32 ? info->image_size : 0;
    stats->key_exec_range_count = info->exec_range_count;
    for (uint16_t i = 0; i < info->exec_range_count; i++) {
        stats->key_exec_ranges[i].begin = info->exec_ranges[i].begin -
            info->guest_base;
        stats->key_exec_ranges[i].end = info->exec_ranges[i].end -
            info->guest_base;
    }
    if (!pe_source_only_cold && !stats->pe32) {
        stats->committed_tbset = g_hash_table_new_full(tbset_entry_hash,
                                                      tbset_entry_equal, g_free, NULL);
        stats->jit_tbset = g_hash_table_new_full(tbset_entry_hash,
                                                tbset_entry_equal, g_free, NULL);
        stats->pending_tbset = g_hash_table_new_full(tbset_entry_hash,
                                                    tbset_entry_equal, g_free, NULL);
    }
    memcpy(stats->source_sha256, info->source_sha256,
           sizeof(stats->source_sha256));
    atomic_store(&stats->guest_begin, info->exec_ranges[0].begin);
    atomic_store(&stats->guest_end,
                 info->exec_ranges[info->exec_range_count - 1].end);
    atomic_store(&stats->source_base, info->guest_base);
    atomic_store(&stats->state, LAT_AOT_V2_MODULE_MISSING);
    stats->next = atomic_load_explicit(&module_stats, memory_order_relaxed);
    atomic_store_explicit(&module_stats, stats, memory_order_release);
    atomic_fetch_add_explicit(&module_stats_count, 1, memory_order_release);
    if (pe_source_only_cold && stats->source_fd >= 0 &&
        (!stats->pe32 || lat_aot_single_generation_live())) {
        atomic_store_explicit(&pending_cold_pe_sources, true, memory_order_release);
    }
    return stats;
}

static LatAotV2ModuleStats *module_stats_for_pc(uint64_t guest_pc)
{
    LatAotV2ModuleStats *fallback = NULL;

    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        uint64_t begin = atomic_load_explicit(&stats->guest_begin,
                                              memory_order_acquire);
        uint64_t end = atomic_load_explicit(&stats->guest_end,
                                            memory_order_acquire);
        if (guest_pc >= begin && guest_pc < end) {
            if (stats->pe_image) {
                return stats;
            }
            if (!fallback) {
                fallback = stats;
            }
        }
    }
    return fallback;
}

static LatAotV2ModuleStats *non_pe_module_stats_for_pc(uint64_t guest_pc)
{
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        uint64_t begin = atomic_load_explicit(&stats->guest_begin,
                                              memory_order_acquire);
        uint64_t end = atomic_load_explicit(&stats->guest_end,
                                            memory_order_acquire);
        if (!stats->pe_image && guest_pc >= begin && guest_pc < end) {
            return stats;
        }
    }
    return NULL;
}

static bool dispatch_miss_tracking_enabled(void)
{
    int enabled = atomic_load_explicit(&dispatch_miss_tracking,
                                       memory_order_acquire);
    if (enabled >= 0) {
        return enabled;
    }
    enabled = getenv("LATX_AOT_V2_TRACK_MISSES") != NULL;
    atomic_store_explicit(&dispatch_miss_tracking, enabled,
                          memory_order_release);
    return enabled;
}

static bool pe_source_for_pc(target_ulong pc, LatGuestPeSourceV2 *source)
{
    LatGuestPeTrackerV2 *tracker = atomic_load_explicit(&pe_tracker,
                                                       memory_order_acquire);
    if (!tracker) {
        return false;
    }

    /* This is file provenance, not a claim that a mutable page can run AOT.
     * page_get_flags() may take mmap_lock, so call it before the tracker lock.
     */
    if (!(page_get_flags(pc) & PAGE_EXEC)) {
        return false;
    }
    pthread_mutex_lock(&elf_tracker_lock);
    bool found = lat_guest_pe_tracker_lookup_v2(tracker, pc, source);
    pthread_mutex_unlock(&elf_tracker_lock);
    return found;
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

static bool pe_source_image_registered_for_pc(uint64_t pc)
{
    bool registered = false;

    pthread_mutex_lock(&elf_tracker_lock);
    for (LatAotV2PeSourceMapping *source = pe_source_mappings; source;
         source = source->next) {
        if (pc < source->guest_start ||
            pc - source->guest_start >= source->mapping_size) {
            continue;
        }
        for (LatAotV2RuntimeInstance *runtime = runtime_instances; runtime;
             runtime = runtime->next) {
            if (!memcmp(runtime->runtime_module->loaded.note.source_sha256,
                        source->info.source_sha256, 32) &&
                atomic_load_explicit(&runtime->instance.active,
                                     memory_order_acquire) &&
                pc >= runtime->instance.guest_begin &&
                pc < runtime->instance.guest_end) {
                registered = true;
                break;
            }
        }
        if (registered) break;
    }
    pthread_mutex_unlock(&elf_tracker_lock);
    return registered;
}

bool latc_aot_v2_is_file_pc(target_ulong guest_pc)
{
    return module_stats_for_pc(guest_pc) || pe_source_for_pc(guest_pc, NULL);
}

void latc_aot_v2_trace_jit_generated(target_ulong guest_pc, uint32_t cflags,
                                   uint32_t guest_size)
{
    if (!cached_trace_jit_generated) {
        return;
    }

    LatGuestPeSourceV2 pe;
    uint8_t elf_digest[32];
    const char *kind = "unclassified";
    char source[65] = "-";
    uint64_t rva = 0;
    uint64_t elf_rva;
    int page_flags = page_get_flags(guest_pc);

    if (pe_source_for_pc(guest_pc, &pe)) {
        kind = "pe";
        digest_hex(pe.sha256, source);
        rva = pe.rva;
    } else if ((page_flags & PAGE_EXEC) &&
               elf_source_for_pc(guest_pc, elf_digest, &elf_rva)) {
        kind = "elf";
        digest_hex(elf_digest, source);
        rva = elf_rva;
    } else if ((page_flags & (PAGE_EXEC | PAGE_ANON)) == (PAGE_EXEC | PAGE_ANON)) {
        LatAotV2ModuleStats *stats = module_stats_for_pc(guest_pc);
        if (!stats || !stats->pe_image) {
            kind = "anonymous";
        }
    }

    /* One write keeps records intact in the shared Wine process log. */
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

static LatAotV2ModuleStats *bitmap_candidate(uint64_t pc, uint32_t cflags,
                                             LatTbKey *key)
{
    if (cflags & CF_INVALID) return NULL;
    LatAotV2ModuleStats *stats = module_stats_for_pc(pc);
    if (deferred_keys && stats && stats->pe_image) {
        fprintf(stderr, "latx: deferred key collection only supports x86-64 ELF\n");
        _exit(125);
    }
    if (!stats || stats->pe32) return NULL;
    uint64_t base = atomic_load(&stats->source_base);
    if (pc < base || !key_in_exact_ranges(stats, pc - base) ||
        (stats->pe_image && read_pe_runtime_jump_pattern(pc, NULL))) return NULL;
    *key = (LatTbKey){ .guest_rva = pc - base, .flags = aot_v2_semantic_flags(cflags) };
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
    /* Strict verification rejects an actual generated JIT TB in
     * latc_bundle_note_tb_generated().  Do not count decode attempts that
     * produce no code as fallbacks. */
    if (aot_v2_strict) {
        return;
    }
    const char *pe_only = getenv("LATX_AOT_V2_COLLECT_PE_ONLY");
    LatAotV2ModuleStats *live_pe_stats;
    if (pe_only && *pe_only) {
        live_pe_stats = live_pe_stats_for_pc(guest_pc);
    } else {
        live_pe_stats = stats ? stats : module_stats_for_pc(guest_pc);
        if (live_pe_stats && !live_pe_stats->pe_image) {
            live_pe_stats = NULL;
        }
    }
    if (live_pe_stats) {
        atomic_fetch_add(&pe_dispatch_misses, 1);
        trace_generated_file_tb_with_stats(live_pe_stats, guest_pc, cflags);
        return;
    }
    stats = non_pe_module_stats_for_pc(guest_pc);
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

static bool miss_trace_enabled(void)
{
    return getenv("LATX_AOT_V2_TRACE_MISSES") ||
        getenv("LATX_AOT_V2_TRACK_MISSES");
}

static void trace_generated_file_tb_with_stats(LatAotV2ModuleStats *stats,
                                               target_ulong guest_pc,
                                               uint32_t cflags)
{
    if (!miss_trace_enabled()) {
        return;
    }
    if (!stats) {
        return;
    }
    uint64_t source_base = atomic_load_explicit(&stats->source_base,
                                                memory_order_acquire);
    char source[65];
    digest_hex(stats->source_sha256, source);
    uint32_t flags = aot_v2_semantic_flags(cflags);
    uint64_t rva = guest_pc - source_base;
    char *key = g_strdup_printf("%s:0x%llx:0x%x", source,
                                (unsigned long long)rva, flags);
    pthread_mutex_lock(&tbset_lock);
    if (!pe_miss_trace_seen) {
        pe_miss_trace_seen = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, NULL);
    }
    bool first = key && !g_hash_table_contains(pe_miss_trace_seen, key);
    if (first) {
        g_hash_table_add(pe_miss_trace_seen, key);
    }
    pthread_mutex_unlock(&tbset_lock);
    if (first) {
        fprintf(stderr,
                "latx: AOT v2 PE miss source=%s base=0x%llx "
                "rva=0x%llx guest_pc=0x%llx flags=0x%x\n", source,
                (unsigned long long)source_base, (unsigned long long)rva,
                (unsigned long long)guest_pc, flags);
    } else {
        g_free(key);
    }
}

void latc_aot_v2_trace_generated_file_tb(target_ulong guest_pc,
                                         uint32_t cflags)
{
    if (!miss_trace_enabled()) {
        return;
    }
    trace_generated_file_tb_with_stats(pe_stats_for_pc(guest_pc, false),
                                       guest_pc, cflags);
}

bool latc_aot_v2_mapping_enabled(void)
{
    const char *enabled = getenv("LATX_AOT_V2");
    if (option_masked_memory ||
        (enabled && (!*enabled || !strcmp(enabled, "0")))) {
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

static void trace_guest_registers(const char *stage, CPUX86State *env,
                                  uint64_t guest_pc)
{
    uint64_t stack0 = 0;
    uint64_t stack70 = 0;
    uint64_t stack130 = 0;
    bool stack0_ok = env && read_mapped_guest_bytes(
        env->regs[R_ESP], &stack0, sizeof(stack0));
    bool stack70_ok = env && read_mapped_guest_bytes(
        env->regs[R_ESP] + 0x78, &stack70, sizeof(stack70));
    bool stack130_ok = env && read_mapped_guest_bytes(
        env->regs[R_ESP] + 0x138, &stack130, sizeof(stack130));

    if (!env) return;
    fprintf(stderr,
            "latx: AOT v2 PE registers stage=%s pid=%d pc=0x%llx "
            "eip=0x%llx stack0=0x%llx stack0_ok=%d "
            "stack70=0x%llx stack70_ok=%d "
            "stack130=0x%llx stack130_ok=%d "
            "rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx "
            "rsi=0x%llx rdi=0x%llx rbp=0x%llx rsp=0x%llx "
            "r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx "
            "r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx "
            "eflags=0x%llx\n",
            stage, getpid(), (unsigned long long)guest_pc,
            (unsigned long long)env->eip,
            (unsigned long long)stack0, stack0_ok,
            (unsigned long long)stack70, stack70_ok,
            (unsigned long long)stack130, stack130_ok,
            (unsigned long long)env->regs[R_EAX],
            (unsigned long long)env->regs[R_EBX],
            (unsigned long long)env->regs[R_ECX],
            (unsigned long long)env->regs[R_EDX],
            (unsigned long long)env->regs[R_ESI],
            (unsigned long long)env->regs[R_EDI],
            (unsigned long long)env->regs[R_EBP],
            (unsigned long long)env->regs[R_ESP],
            (unsigned long long)env->regs[R_R8],
            (unsigned long long)env->regs[R_R9],
            (unsigned long long)env->regs[R_R10],
            (unsigned long long)env->regs[R_R11],
            (unsigned long long)env->regs[R_R12],
            (unsigned long long)env->regs[R_R13],
            (unsigned long long)env->regs[R_R14],
            (unsigned long long)env->regs[R_R15],
            (unsigned long long)env->eflags);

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

static LatAotV2ModuleStats *pe_stats_for_pc(uint64_t guest_pc,
                                            bool verify_mapping)
{
    LatAotV2PeSourceMapping *candidate = NULL;
    const char *trace_value = getenv("LATX_AOT_V2_TRACE_PE_COLLECT");
    bool trace = trace_value && *trace_value;

    pthread_mutex_lock(&elf_tracker_lock);
    for (LatAotV2PeSourceMapping *source = pe_source_mappings; source;
         source = source->next) {
        for (uint16_t i = 0; i < source->info.exec_range_count; i++) {
            const LatGuestPeRangeV2 *range = &source->info.exec_ranges[i];
            if (guest_pc >= range->begin && guest_pc < range->end) {
                candidate = source;
                break;
            }
        }
        if (candidate) break;
    }
    pthread_mutex_unlock(&elf_tracker_lock);

    if (!candidate || (verify_mapping &&
                       !mapped_pe_bytes_match(candidate))) {
        if (trace) {
            fprintf(stderr,
                    "latx: PE collect rejected pc=0x%llx candidate=%s\n",
                    (unsigned long long)guest_pc,
                    candidate ? "mapped-bytes-mismatch" : "no-live-range");
        }
        return NULL;
    }
    if (verify_mapping && trace) {
        static _Atomic uint64_t trace_count;
        uint64_t index = atomic_fetch_add(&trace_count, 1);
        if (index < 256) {
            char source[65];
            char path[4096] = "unknown";
            char fd_path[64];
            digest_hex(candidate->info.source_sha256, source);
            snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d",
                     candidate->fd);
            ssize_t length = readlink(fd_path, path, sizeof(path) - 1);
            if (length >= 0) path[length] = '\0';
            fprintf(stderr,
                    "latx: PE collect candidate pc=0x%llx base=0x%llx "
                    "start=0x%llx size=0x%llx source=%s path=%s\n",
                    (unsigned long long)guest_pc,
                    (unsigned long long)candidate->info.guest_base,
                    (unsigned long long)candidate->guest_start,
                    (unsigned long long)candidate->mapping_size, source, path);
        }
    }
    pthread_mutex_lock(&elf_tracker_lock);
    LatAotV2ModuleStats *stats = add_pe_module_stats(candidate);
    pthread_mutex_unlock(&elf_tracker_lock);
    return stats;
}

static LatAotV2ModuleStats *live_pe_stats_for_pc(uint64_t guest_pc)
{
    return pe_stats_for_pc(guest_pc, true);
}

static bool pe_manifest_status(const char *manifest, struct stat *status)
{
    int result = stat(manifest, status);
    if ((result && errno == ENOENT) ||
        (!result && S_ISREG(status->st_mode) && !status->st_size)) {
        atomic_store_explicit(&pe_manifest_empty_until,
            g_get_monotonic_time() + LAT_AOT_V2_PE_MANIFEST_EMPTY_RETRY_US,
            memory_order_relaxed);
        return false;
    }
    return !result && S_ISREG(status->st_mode);
}

static bool pe_manifest_changed(const char *manifest, const struct stat *current)
{
    static pthread_mutex_t signature_lock = PTHREAD_MUTEX_INITIALIZER;
    static char signature_path[4096];
    static struct stat signature;
    pthread_mutex_lock(&signature_lock);
    bool changed = strcmp(signature_path, manifest) ||
        signature.st_dev != current->st_dev ||
        signature.st_ino != current->st_ino ||
        signature.st_size != current->st_size ||
        signature.st_mtim.tv_sec != current->st_mtim.tv_sec ||
        signature.st_mtim.tv_nsec != current->st_mtim.tv_nsec ||
        signature.st_ctim.tv_sec != current->st_ctim.tv_sec ||
        signature.st_ctim.tv_nsec != current->st_ctim.tv_nsec;
    if (changed) {
        snprintf(signature_path, sizeof(signature_path), "%s", manifest);
        signature = *current;
    }
    pthread_mutex_unlock(&signature_lock);
    return changed;
}

static void sync_lookup_pe_manifest(target_ulong guest_pc)
{
    const char *manifest = pe_manifest_path();
    if (!manifest || !*manifest) return;
    /* An optional producer may not exist. Do not probe an empty file for
     * every guest PC, or read the clock on every dispatch. A new PE mmap
     * clears the deadline so its next lookup can check immediately.
     */
    static __thread unsigned empty_checks;
    int64_t empty_until = atomic_load_explicit(&pe_manifest_empty_until,
                                               memory_order_relaxed);
    if (empty_until && ((++empty_checks & 31u) ||
                        g_get_monotonic_time() < empty_until)) {
        return;
    }
    uint64_t resync_begin = atomic_load_explicit(&pe_manifest_resync_begin,
                                                 memory_order_acquire);
    uint64_t resync_end = atomic_load_explicit(&pe_manifest_resync_end,
                                               memory_order_acquire);
    bool resync = resync_begin && guest_pc >= resync_begin &&
                  guest_pc < resync_end;

    if (!resync && (pe_source_for_pc(guest_pc, NULL) ||
                    pe_source_image_registered_for_pc(guest_pc) ||
                    module_stats_for_pc(guest_pc))) {
        return;
    }
    struct stat status;
    if (!pe_manifest_status(manifest, &status)) {
        return;
    }
    if (empty_until) {
        atomic_store_explicit(&pe_manifest_empty_until, 0, memory_order_relaxed);
    }
    bool changed = pe_manifest_changed(manifest, &status);
    if (getenv("LATX_AOT_V2_TRACE_PE_CANDIDATES")) {
        fprintf(stderr,
                "latx: PE manifest sync pid=%d pc=0x%llx resync=%d changed=%d\n",
                getpid(), (unsigned long long)guest_pc, resync, changed);
    }
    if (!resync && !changed) {
        return;
    }
    if (have_mmap_lock()) {
        sync_pe_manifest(guest_pc, true);
        return;
    }
    mmap_lock();
    sync_pe_manifest(guest_pc, true);
    mmap_unlock();
}

static bool pe32_compat_mode(const CPUX86State *env)
{
    const uint32_t required = HF_LMA_MASK | HF_PE_MASK | HF_CS32_MASK | HF_SS32_MASK;
    const uint32_t mode = required | HF_CS64_MASK | HF_VM_MASK | HF_ADDSEG_MASK;

    return (env->hflags & mode) == required &&
        !(env->segs[R_CS].base | env->segs[R_SS].base |
          env->segs[R_DS].base | env->segs[R_ES].base);
}

void latc_aot_v2_note_jit_key(target_ulong guest_pc, uint32_t cflags)
{
    if (read_only_mapping_enabled) {
        if (cached_disable_exec) {
            /* Keep PE discovery at first translation in load-only mode. */
            sync_lookup_pe_manifest(guest_pc);
        }
        /* Read-only mode has no submission socket. Only tracing needs keys. */
        if (!trace_jit_key(guest_pc)) {
            return;
        }
    }
    if (key_bitmap_enabled || pe_source_only_cold || !latc_aot_v2_mapping_enabled()) {
        return;
    }
    if (pe_source_for_pc(guest_pc, NULL) &&
        read_pe_runtime_jump_pattern(guest_pc, NULL)) {
        return;
    }
    bool pe_only = getenv("LATX_AOT_V2_COLLECT_PE_ONLY") != NULL;
    LatAotV2ModuleStats *collect_stats = pe_only ?
        live_pe_stats_for_pc(guest_pc) : module_stats_for_pc(guest_pc);
    if (pe_only && !collect_stats) {
        sync_lookup_pe_manifest(guest_pc);
        collect_stats = live_pe_stats_for_pc(guest_pc);
        if (!collect_stats) {
            return;
        }
    }
    if (lat_aot_single_generation_cold() &&
        (!collect_stats || !collect_stats->pe_image)) {
        return;
    }
    bool trace = trace_jit_key(guest_pc);
    if (trace) {
        LatGuestPeSourceV2 tracked;
        LatGuestPeTrackerV2 *tracker = atomic_load_explicit(
            &pe_tracker, memory_order_acquire);
        bool tracked_found = false;
        char config_digest[65] = "unavailable";
        char config_bytes[2049] = "";
        if (tracker) {
            pthread_mutex_lock(&elf_tracker_lock);
            tracked_found = lat_guest_pe_tracker_lookup_v2(
                tracker, guest_pc, &tracked);
            pthread_mutex_unlock(&elf_tracker_lock);
        }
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
                "pe_source=%d tracked=%d lookup=miss cflags=0x%x "
                "semantic=0x%x config=%s config_bytes=%s\n",
                (unsigned long long)guest_pc, getpid(),
                page_get_flags(guest_pc), pe_source_for_pc(guest_pc, NULL),
                tracked_found, cflags, aot_v2_semantic_flags(cflags),
                config_digest, config_bytes);
        if (tracked_found) {
            fprintf(stderr,
                    "latx: note-key tracked base=0x%llx rva=0x%llx\n",
                    (unsigned long long)tracked.guest_base,
                    (unsigned long long)tracked.rva);
        }
    }
    if (getenv("LATC_STRICT_AOT_COLLECT") &&
        getenv("LATC_STRICT_AOT_COLLECT_NO_SUBMIT")) {
        return;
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
        if (getenv("LATC_STRICT_AOT_COLLECT") && !key_journal_enabled) {
            bool flush;
            pthread_mutex_lock(&tbset_lock);
            int current_pid = getpid();
            if (strict_submission_pid != current_pid) {
                strict_submission_pid = current_pid;
                strict_submission_count = 0;
            }
            strict_submission_count++;
            flush = strict_submission_count <= 8 ||
                    strict_submission_count % 64 == 0;
            pthread_mutex_unlock(&tbset_lock);
            if (flush) {
                LatAotV2ModuleStats *flush_stats = module_stats_for_pc(guest_pc);
                guint pending_before = flush_stats && flush_stats->pending_tbset ?
                    g_hash_table_size(flush_stats->pending_tbset) : 0;
                bool submitted = submit_runtime_tbsets();
                guint pending_after = flush_stats && flush_stats->pending_tbset ?
                    g_hash_table_size(flush_stats->pending_tbset) : 0;
                if (trace) {
                    fprintf(stderr,
                            "latx: strict sync flush pid=%d stats=%p fd=%d "
                            "count=%u pending=%u->%u submitted=%d\n",
                            current_pid, (void *)flush_stats,
                            flush_stats ? flush_stats->source_fd : -1,
                            strict_submission_count, pending_before,
                            pending_after, submitted);
                }
            }
        }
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
    if (key_bitmap_enabled || pe_source_only_cold) return true;
    const char *socket = lat_aot_socket_path();
    bool cold = lat_aot_single_generation_cold();
    if (!socket || !*socket || (cold && !single_cold_config)) return true;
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
            pthread_mutex_unlock(&submission_lock);
            return false;
        }
        pthread_mutex_lock(&session_state_lock);
        submission_session = session_id;
        pthread_mutex_unlock(&session_state_lock);
    }
    if (submission_channel < 0 && !getenv("LATC_STRICT_AOT_COLLECT") &&
        !lat_aot_ensure_daemon()) {
        atomic_fetch_add(&compiler_submission_failures, 1);
        pthread_mutex_unlock(&submission_lock);
        return false;
    }
    int config_fd = -1;
    if (cold) {
        char error[128];
        config_fd = sealed_config_fd("latc-single-config", single_cold_config,
                                     error, sizeof(error));
        if (config_fd < 0) {
            atomic_fetch_add(&compiler_submission_failures, 1);
            if (getenv("LATX_AOT_V2_REPORT")) fprintf(stderr, "latx: %s\n", error);
            pthread_mutex_unlock(&submission_lock);
            return false;
        }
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
        if (!failed && stats->pe_image && !cold) {
            gsize size = 0;
            const void *bytes = pe_submission_config ?
                g_bytes_get_data(pe_submission_config, &size) : NULL;
            failed = lat_tb_key_set_append_submission_config(output_fd,
                         bytes, size, error, sizeof(error)) != 0;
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
            if (cold) {
                submit_result = latcd_client_submit_single_keys(socket, submission_channel,
                    stats->source_fd, tbset_fd, config_fd, LATCD_PRIORITY_LIBRARY,
                    submission_session, request_id, request_id, error, sizeof(error));
            } else if (submission_channel >= 0) {
                submit_result = submission_session ?
                    latcd_client_channel_submit_session_keys_fd(
                        submission_channel, submission_session,
                        stats->source_fd, tbset_fd, LATCD_PRIORITY_LIBRARY,
                        request_id, error, sizeof(error)) :
                    latcd_client_channel_submit_keys_fd(
                        submission_channel, stats->source_fd, tbset_fd,
                        LATCD_PRIORITY_LIBRARY, request_id, request_id,
                        error, sizeof(error));
            } else {
                submit_result = submission_session ?
                    latcd_client_submit_session_keys_fd(
                        socket, submission_session, stats->source_fd,
                        tbset_fd, LATCD_PRIORITY_LIBRARY, request_id,
                        error, sizeof(error)) :
                    latcd_client_submit_keys_fd(
                        socket, stats->source_fd, tbset_fd,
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
        long debounce_ns = getenv("LATC_STRICT_AOT_COLLECT") ?
                           1000 * 1000 : 100 * 1000 * 1000;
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
    if (key_bitmap_enabled || lat_aot_read_only()) return;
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
    if (lat_aot_single_generation_cold() ||
        atomic_load_explicit(&active, memory_order_acquire)) {
        session_start_heartbeat_thread();
        if (!lat_aot_single_generation_cold() ||
            atomic_load_explicit(&deferred_pending_keys, memory_order_acquire)) {
            schedule_runtime_tbset_submission();
        }
    }
}

static bool precompile_enabled(void)
{
    const char *value = getenv("LATX_AOT_V2_PRECOMPILE");
    return !key_bitmap_enabled && !lat_aot_read_only() && value && !strcmp(value, "1") &&
           (!lat_aot_single_generation_cold() || single_cold_config);
}

static bool register_cold_source(int source_fd, const uint8_t source[32])
{
    char error[256] = "cannot attach source registration session";
    int result = -1;
    if (session_ensure_attached()) {
        pthread_mutex_lock(&session_state_lock);
        uint64_t id = session_id, participant = session_participant_id;
        pthread_mutex_unlock(&session_state_lock);
        int fd = sealed_config_fd("latc-single-config", single_cold_config,
                                  error, sizeof(error));
        if (fd >= 0) {
            error[0] = '\0';
            result = latcd_client_register_single_source(lat_aot_socket_path(),
                source_fd, fd, id, participant, error, sizeof(error));
            close(fd);
        }
    }
    if (!result) {
        atomic_fetch_add(&source_registrations, 1);
    } else {
        atomic_fetch_add(&source_registration_failures, 1);
        char hex[65];
        digest_hex(source, hex);
        fprintf(stderr, "latx: deferred AOT source registration failed source=%s: %s\n",
                hex, error[0] ? error : strerror(errno));
    }
    return result == 0;
}

static void mark_cold_path(int fd)
{
    char name[32], path[PATH_MAX];
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    ssize_t size = readlink(name, path, sizeof(path));
    if (size <= 1 || size >= (ssize_t)sizeof(path) || path[0] != '/') return;
    path[size] = '\0';

    pthread_mutex_lock(&elf_tracker_lock);
    if (!cold_marked_paths) {
        cold_marked_paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
    if (!g_hash_table_contains(cold_marked_paths, path)) {
        char *marked = g_strdup(path);
        g_hash_table_add(cold_marked_paths, marked);
        g_queue_push_tail(&cold_pending_paths, marked);
    }
    pthread_mutex_unlock(&elf_tracker_lock);
}

static void drain_cold_path_marks(void)
{
    if (!single_cold_config || have_mmap_lock()) return;

    for (;;) {
        g_autoptr(GByteArray) batch = g_byte_array_new();
        unsigned count = 0;
        pthread_mutex_lock(&elf_tracker_lock);
        while (!g_queue_is_empty(&cold_pending_paths)) {
            const char *path = g_queue_peek_head(&cold_pending_paths);
            size_t size = strlen(path) + 1;
            if (batch->len + size > LATCD_COLD_PATH_BYTES) break;
            g_byte_array_append(batch, (const guint8 *)path, size);
            g_queue_pop_head(&cold_pending_paths);
            count++;
        }
        pthread_mutex_unlock(&elf_tracker_lock);
        if (!count) return;

        char error[256] = "cannot attach source registration session";
        if (session_ensure_attached()) {
            pthread_mutex_lock(&session_state_lock);
            uint64_t id = session_id, participant = session_participant_id;
            pthread_mutex_unlock(&session_state_lock);
            g_autoptr(GBytes) paths = g_byte_array_free_to_bytes(g_steal_pointer(&batch));
            int paths_fd = sealed_config_fd("latc-cold-paths", paths, error, sizeof(error));
            int config_fd = paths_fd >= 0 ? sealed_config_fd("latc-single-config",
                single_cold_config, error, sizeof(error)) : -1;
            int result = config_fd < 0 ? -1 : latcd_client_mark_single_paths(
                lat_aot_socket_path(), paths_fd, config_fd, id, participant,
                error, sizeof(error));
            if (config_fd >= 0) close(config_fd);
            if (paths_fd >= 0) close(paths_fd);
            if (!result) {
                atomic_fetch_add(&source_registrations, count);
                continue;
            }
        }
        atomic_fetch_add(&source_registration_failures, count);
        fprintf(stderr, "latx: cold AOT path registration failed (%u paths): %s\n",
                count, error);
    }
}

static void drain_cold_pe_sources(void)
{
    if (!pe_source_only_cold || !single_cold_config || have_mmap_lock() ||
        aot_v2_strict || aot_v2_reject_miss || getenv("LATC_STRICT_FILE_AOT") ||
        !atomic_exchange_explicit(&pending_cold_pe_sources, false,
                                  memory_order_acq_rel)) return;

    /* Mapping discovery runs under mmap_lock; submit only after releasing it. */
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats; stats = stats->next) {
        if (!stats->pe_image || (stats->pe32 && !lat_aot_single_generation_live()) ||
            stats->source_fd < 0 ||
            atomic_load(&stats->state) != LAT_AOT_V2_MODULE_MISSING ||
            atomic_exchange(&stats->cold_source_registered, true)) continue;
        if (!register_cold_source(stats->source_fd, stats->source_sha256)) {
            atomic_store(&stats->cold_source_registered, false);
        }
    }
}

static int precompile_source(int source_fd, char *error, size_t error_size)
{
    pthread_mutex_lock(&submission_lock);
    bool ready = lat_aot_ensure_daemon();
    pthread_mutex_unlock(&submission_lock);
    if (!ready) {
        snprintf(error, error_size, "latcd unavailable for precompile");
        return -1;
    }
    const char *socket = lat_aot_socket_path();
    const char *cache = lat_aot_cache_path();
    if (!socket || !*socket || !cache || !*cache) {
        snprintf(error, error_size,
                 "LATX_AOT_V2_PRECOMPILE requires cache and latcd socket");
        errno = EINVAL;
        return -1;
    }
    uint64_t sequence = atomic_fetch_add(&precompile_request_sequence, 1) + 1;
    uint64_t request_id = ((uint64_t)getpid() << 32) ^
                          UINT64_C(0x8000000000000000) ^ sequence;
    atomic_fetch_add(&precompile_requests, 1);
    int result;
    if (lat_aot_single_generation_cold()) {
        int fd = sealed_config_fd("latc-single-config", single_cold_config,
                                  error, error_size);
        result = fd < 0 ? -1 : latcd_client_precompile_single_source(
            socket, source_fd, fd, request_id, error, error_size);
        if (fd >= 0) close(fd);
    } else {
        result = latcd_client_precompile_source(socket, source_fd, request_id,
                                                error, error_size);
    }
    if (result) {
        atomic_fetch_add(&precompile_failures, 1);
        return -1;
    }
    atomic_fetch_add(&precompile_successes, 1);
    return 0;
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

static void drain_mappings(void)
{
    if (have_mmap_lock() ||
        ((lat_aot_read_only() || lat_aot_single_generation_cold()) && !prepared)) {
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
            lat_guest_elf_set_cache_directory_v2(
                lat_aot_read_only() && !trusted_cache_identities ?
                    NULL : lat_aot_cache_path());
            elf_tracker = lat_guest_elf_tracker_new_v2();
        }
        const LatGuestElfInfoV2 *info = NULL;
        LatAotV2ModuleStats *cold_source = NULL;
        int added = 0;
        char error[256] = {0};
        int result = !elf_tracker || lat_guest_elf_tracker_note_v2(
            elf_tracker, pending->fd, pending->guest_start,
            pending->mapping_size, pending->file_offset, TARGET_PAGE_SIZE,
            verify_initial_exec_reservation, pending,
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
            if (!registered && precompile_enabled()) {
                if (!precompile_source(pending->fd, error, sizeof(error))) {
                    error[0] = '\0';
                    registered = register_discovered_module(
                        info, &instance, error, sizeof(error));
                }
            }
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
                if (lat_aot_single_generation_cold()) {
                    if (!key_bitmap_enabled && single_cold_config && !registered &&
                        !atomic_load(&stats->cold_source_registered) &&
                        !getenv("LATX_AOT_V2_COLLECT_PE_ONLY") &&
                        !aot_v2_strict && !aot_v2_reject_miss &&
                        !getenv("LATC_STRICT_FILE_AOT")) {
                        cold_source = stats;
                    }
                } else {
                    latc_aot_v2_collect_existing_jit_tbs(info->guest_begin,
                                                        info->guest_end);
                }
            }
            if (instance) {
                instance->stats = stats;
                if (stats) {
                    atomic_fetch_add_explicit(&stats->live_instances, 1,
                                              memory_order_release);
                }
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
        if (cold_source && register_cold_source(pending->fd, cold_source->source_sha256)) {
            atomic_store(&cold_source->cold_source_registered, true);
        }
        close(pending->fd);
        free(pending);
    }
}

void latc_aot_v2_drain_mmaps(void)
{
    if (cold_path_marks) {
        if (single_cold_config && !have_mmap_lock() && pe_manifest_path()) {
            mmap_lock();
            sync_pe_manifest(0, false);
            mmap_unlock();
        }
        drain_cold_path_marks();
        return;
    }
    drain_mappings();
    drain_cold_pe_sources();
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

static bool read_pe_runtime_jump_pattern(uint64_t guest_pc, uint64_t *target)
{
    uint8_t bytes[LAT_PE_RUNTIME_JUMP_SIZE];
    if (!read_mapped_guest_bytes(guest_pc, bytes, sizeof(bytes)) ||
        !lat_pe_runtime_jump_v2(bytes, sizeof(bytes), target)) {
        return false;
    }
    return true;
}

static bool read_pe_runtime_jump(uint64_t guest_pc, uint64_t *target)
{
    uint64_t destination;
    if (!read_pe_runtime_jump_pattern(guest_pc, &destination) ||
        !destination || !guest_range_valid_untagged(destination, 1) ||
        !page_check_range(destination, 1, PAGE_EXEC)) {
        return false;
    }
    if (target) *target = destination;
    return true;
}

static bool mapped_pe_header_matches(const LatGuestPeInfoV2 *info)
{
    uint8_t dos[64], nt[84];
    bool pe32 = info->machine == LAT_PE_MACHINE_I386;

    /* Confirm a live image, not a raw section at an unrelated address.
     * Wine can rewrite ImageBase to the actual load address.
     */
    return read_mapped_guest_bytes(info->guest_base, dos, sizeof(dos)) &&
           !memcmp(dos, "MZ", 2) && ldl_le_p(dos + 0x3c) == info->nt_offset &&
           read_mapped_guest_bytes(info->guest_base + info->nt_offset, nt,
                                   sizeof(nt)) &&
           !memcmp(nt, "PE\0\0", 4) && lduw_le_p(nt + 4) == info->machine &&
           lduw_le_p(nt + 24) == (pe32 ? 0x10b : 0x20b) &&
           (!pe32 || ldl_le_p(nt + 52) == info->preferred_base ||
                     ldl_le_p(nt + 52) == info->guest_base) &&
           ldl_le_p(nt + 40) == info->entry_rva &&
           ldl_le_p(nt + 80) == info->image_size;
}

static bool reuse_pe_mapping_digest(const struct stat *file_stat,
                                    uint64_t guest_start, uint64_t mapping_size,
                                    uint64_t file_offset, bool image_view,
                                    uint8_t digest[32])
{
    bool found = false;

    /* Only reuse an existing live view, while its source fd pins the inode. */
    pthread_mutex_lock(&elf_tracker_lock);
    for (LatAotV2PeSourceMapping *source = pe_source_mappings; source;
         source = source->next) {
        if (source->guest_start == guest_start &&
            source->mapping_size == mapping_size &&
            source->file_offset == file_offset && source->image_view == image_view &&
            lat_guest_pe_same_file_v2(&source->file_stat, file_stat)) {
            memcpy(digest, source->info.source_sha256, 32);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&elf_tracker_lock);
    return found;
}

static bool trusted_pe_digest(const char *cache, const struct stat *st,
                              uint8_t digest[32])
{
    if (!single_config_ready || !lat_guest_cached_digest_v2(cache, st, false, digest)) {
        return false;
    }
    int dir = open(cache, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return false;
    LatSingleCurrent current;
    bool found = !lat_single_current_read(dir, digest, &current) &&
        !memcmp(current.config_sha256, single_config_digest, sizeof(single_config_digest));
    close(dir);
    return found;
}

static void note_pe_image(int fd, uint64_t guest_start,
                          uint64_t mapping_size, uint64_t file_offset,
                          bool image_view)
{
    LatGuestPeInfoV2 info;
    struct stat file_stat;
    char error[256] = {0};
    LatPeModulePipeline pipeline = {0};

    assert(have_mmap_lock());
    int inspected = image_view ?
        lat_guest_pe_inspect_image_v2(fd, guest_start, mapping_size,
                                     &info, &file_stat, error, sizeof(error)) :
        lat_guest_pe_inspect_mapping_v2(fd, guest_start, mapping_size,
                                       file_offset, &info, &file_stat,
                                       error, sizeof(error));
    if (!inspected && !cold_path_marks && !image_view &&
        info.machine == LAT_PE_MACHINE_I386 &&
        info.guest_base != info.preferred_base) {
        /* Wine may still be applying fixups. Promote the header when this
         * image is first used and the full executable view can be checked.
         */
        return;
    }
    if (!inspected && !mapped_pe_header_matches(&info)) {
        atomic_fetch_add_explicit(&pe_source_header_rejects, 1,
                                  memory_order_relaxed);
        snprintf(error, sizeof(error), "mapped PE header mismatch");
        errno = ENOEXEC;
        inspected = -1;
    }
    if (!inspected && cold_path_marks) {
        mark_cold_path(fd);
        return;
    }
    if (!inspected) {
        uint8_t digest[32];
        bool reused = reuse_pe_mapping_digest(&file_stat, guest_start,
                                              mapping_size, file_offset,
                                              image_view, digest);
        bool identity_hit = !reused && trusted_cache_identities &&
            file_stat.st_uid == geteuid() && file_stat.st_nlink == 1 &&
            !(file_stat.st_mode & 0222) &&
            trusted_pe_digest(lat_aot_cache_path(), &file_stat, digest);
        if (!reused && !identity_hit && info.exec_range_count &&
            !getenv("LATX_AOT_V2_DISABLE_PE_LOAD")) {
            start_pe_pipeline(&file_stat, &pipeline);
        }
        inspected = lat_guest_pe_identify_v2(fd, &file_stat,
                                              (reused || identity_hit) ? digest : NULL,
                                              &info,
                                              error, sizeof(error));
        if (pipeline.started && (inspected ||
            memcmp(info.source_sha256, pipeline.digest, sizeof(pipeline.digest)))) {
            discard_pe_pipeline(&pipeline);
        }
        if (!inspected && reused) {
            atomic_fetch_add_explicit(&pe_source_hash_reuses, 1, memory_order_relaxed);
        } else if (!inspected && identity_hit) {
            atomic_fetch_add_explicit(&pe_source_identity_hits, 1, memory_order_relaxed);
        } else if (!inspected) {
            atomic_fetch_add_explicit(&pe_source_hashes, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&pe_source_hash_bytes, file_stat.st_size,
                                      memory_order_relaxed);
        }
    }
    if (inspected) {
        if (getenv("LATX_AOT_V2_TRACE_PE_CANDIDATES")) {
            fprintf(stderr,
                    "latx: AOT v2 PE candidate rejected pid=%d start=0x%llx "
                    "size=0x%llx offset=0x%llx reason=%s\n", getpid(),
                    (unsigned long long)guest_start,
                    (unsigned long long)mapping_size,
                    (unsigned long long)file_offset,
                    error[0] ? error : strerror(errno));
        }
        return;
    }

    pthread_mutex_lock(&elf_tracker_lock);
    LatGuestPeTrackerV2 *tracker = atomic_load_explicit(&pe_tracker,
                                                       memory_order_relaxed);
    if (!tracker) {
        tracker = lat_guest_pe_tracker_new_v2();
        atomic_store_explicit(&pe_tracker, tracker, memory_order_release);
    }
    lat_guest_pe_tracker_note_v2(tracker, &info);
    bool covers_exec = true;
    for (uint16_t i = 0; i < info.exec_range_count; i++) {
        if (info.exec_ranges[i].begin < guest_start ||
            info.exec_ranges[i].end > guest_start + mapping_size) {
            covers_exec = false;
            break;
        }
    }
    const char *cache = lat_aot_cache_path();
    LatAotV2PeSourceMapping *source =
        info.exec_range_count && cache && *cache ?
        g_new0(LatAotV2PeSourceMapping, 1) : NULL;
    if (source) {
        source->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (source->fd < 0) {
            g_free(source);
        } else {
            source->guest_start = guest_start;
            source->mapping_size = mapping_size;
            source->file_offset = file_offset;
            source->image_view = image_view;
            source->file_stat = file_stat;
            source->info = info;
            source->next = pe_source_mappings;
            pe_source_mappings = source;
            add_pe_module_stats(source);
            const char *trace_bytes = getenv("LATX_AOT_V2_TRACE_PE_BYTES");
            if (trace_bytes && *trace_bytes) {
                char digest[65];
                digest_hex(info.source_sha256, digest);
                if (!strcmp(trace_bytes, digest)) {
                    fprintf(stderr,
                            "latx: AOT v2 PE bytes pid=%d source=%s "
                            "base=0x%llx validated=%d\n", getpid(), digest,
                            (unsigned long long)info.guest_base,
                            mapped_pe_bytes_match(source));
                }
            }
            if (covers_exec &&
                !getenv("LATX_AOT_V2_DISABLE_PE_LOAD")) {
                register_pe_source_with_pipeline(
                    source, thread_cpu ? thread_cpu->tcg_cflags : 0, &pipeline);
            }
        }
    }
    if (getenv("LATX_AOT_V2_REPORT")) {
        char digest[65];
        char fd_path[64];
        char source_path[256] = "unknown";
        snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", fd);
        ssize_t path_length = readlink(fd_path, source_path,
                                       sizeof(source_path) - 1);
        if (path_length >= 0) {
            source_path[path_length] = '\0';
        }
        digest_hex(info.source_sha256, digest);
        fprintf(stderr,
                "latx: AOT v2 discovered PE pid=%d source=%s base=0x%llx "
                "preferred=0x%llx mapping=0x%llx-0x%llx offset=0x%llx "
                "exec_ranges=%u source_mapping=%d path=%s\n", getpid(), digest,
                (unsigned long long)info.guest_base,
                (unsigned long long)info.preferred_base,
                (unsigned long long)guest_start,
                (unsigned long long)(guest_start + mapping_size),
                (unsigned long long)file_offset, info.exec_range_count,
                source != NULL, source_path);
    }
    pthread_mutex_unlock(&elf_tracker_lock);
    if (pipeline.started) {
        discard_pe_pipeline(&pipeline);
    }
}

/* Wine copies sections whose file and image page offsets differ. Cold mode
 * only registers the file; PE32 may also retain the header for warm lookup. */
static void note_pe_header(int fd, uint64_t base, uint64_t size)
{
    if (!base || (!cold_path_marks && base > UINT32_MAX) ||
        size > UINT64_MAX - base) {
        return;
    }
    LatPeImageV2 image;
    if (lat_pe_image_read_x86_fd_v2(fd, &image, NULL, 0) ||
        (!cold_path_marks && image.machine != LAT_PE_MACHINE_I386) ||
        size < image.header_size) {
        return;
    }
    bool needs_promotion = image.preferred_base != base;
    for (uint16_t i = 0; i < image.section_count; i++) {
        const LatPeSectionV2 *section = &image.sections[i];
        if (lat_pe_section_exec_size_v2(section) &&
            ((section->rva ^ section->raw_offset) & ~TARGET_PAGE_MASK)) {
            needs_promotion = true;
            break;
        }
    }
    LatAotV2PeSourceMapping candidate = {
        .guest_start = base, .mapping_size = image.image_size,
        .header_end = base + size, .image_view = true,
    };
    if ((!cold_path_marks && !needs_promotion) ||
        lat_guest_pe_inspect_image_v2(fd, base, image.image_size,
            &candidate.info, &candidate.file_stat, NULL, 0) ||
        !mapped_pe_header_matches(&candidate.info)) {
        return;
    }
    if (cold_path_marks) {
        mark_cold_path(fd);
        return;
    }
    candidate.fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (candidate.fd < 0) {
        return;
    }
    LatAotV2PeSourceMapping *source = g_new(LatAotV2PeSourceMapping, 1);
    *source = candidate;
    pthread_mutex_lock(&elf_tracker_lock);
    source->next = pe32_header_mappings;
    pe32_header_mappings = source;
    atomic_store_explicit(&pe32_headers_pending, true, memory_order_release);
    pthread_mutex_unlock(&elf_tracker_lock);
}

static void promote_pe32_header(uint64_t pc)
{
    if (pc > UINT32_MAX ||
        !atomic_load_explicit(&pe32_headers_pending, memory_order_acquire)) {
        return;
    }
    mmap_lock();
    pthread_mutex_lock(&elf_tracker_lock);
    LatAotV2PeSourceMapping *ready = NULL;
    for (LatAotV2PeSourceMapping **link = &pe32_header_mappings; *link;) {
        LatAotV2PeSourceMapping *source = *link;
        bool contains = false;
        for (uint16_t i = 0; i < source->info.exec_range_count; i++) {
            const LatGuestPeRangeV2 *range = &source->info.exec_ranges[i];
            contains |= pc >= range->begin && pc < range->end;
        }
        if (!contains) {
            link = &source->next;
            continue;
        }
        bool matches = mapped_pe_bytes_match(source);
        if (!matches && source->info.guest_base == source->info.preferred_base) {
            link = &source->next;
            continue;
        }
        *link = source->next;
        if (matches) {
            ready = source;
            break;
        }
        /* A rejected rebased view stays JIT-only until a new header map. */
        close(source->fd);
        g_free(source);
    }
    atomic_store_explicit(&pe32_headers_pending, pe32_header_mappings != NULL,
                          memory_order_release);
    pthread_mutex_unlock(&elf_tracker_lock);
    if (ready) {
        note_pe_image(ready->fd, ready->guest_start, ready->mapping_size, 0, true);
        close(ready->fd);
        g_free(ready);
    }
    mmap_unlock();
}

void latc_aot_v2_note_pe_mmap(int fd, uint64_t guest_start,
                              uint64_t mapping_size, uint64_t file_offset)
{
    if (!latc_aot_v2_mapping_enabled()) {
        close(fd);
        return;
    }
    atomic_store_explicit(&latc_aot_v2_dispatch_state, LATC_AOT_V2_DISPATCH_NORMAL,
                          memory_order_release);
    note_pe_image(fd, guest_start, mapping_size, file_offset, false);
    if (!file_offset) {
        note_pe_header(fd, guest_start, mapping_size);
    }
    if (pe_manifest_path() && mapping_size &&
        guest_start <= UINT64_MAX - mapping_size) {
        atomic_store_explicit(&pe_manifest_empty_until, 0, memory_order_relaxed);
        atomic_store_explicit(&pe_manifest_resync_end, guest_start + mapping_size,
                              memory_order_release);
        atomic_store_explicit(&pe_manifest_resync_begin, guest_start,
                              memory_order_release);
    }
}

static void process_pe_manifest_lines(char *buffer, size_t complete,
                                      uint64_t guest_pc, bool filter_pc)
{
    char *line = buffer;

    buffer[complete] = '\0';
    while (line < buffer + complete) {
        char *end = strchr(line, '\n');
        if (!end) break;
        *end = '\0';
        unsigned long long base, size;
        char path[4096];
        if (sscanf(line, "%llx\t%llx\t%4095[^\n]", &base, &size, path) != 3 ||
            !base || !size || base > UINT64_MAX - size ||
            (filter_pc && (guest_pc < base || guest_pc - base >= size))) {
            line = end + 1;
            continue;
        }
        int image_fd = open(path, O_RDONLY | O_CLOEXEC);
        if (getenv("LATX_AOT_V2_TRACE_PE_CANDIDATES") &&
            strstr(path, "chrome.dll")) {
            fprintf(stderr,
                    "latx: PE manifest row pid=%d base=0x%llx size=0x%llx open=%d path=%s\n",
                    getpid(), base, size, image_fd, path);
        }
        if (image_fd >= 0) {
            note_pe_image(image_fd, base, size, 0, true);
            close(image_fd);
        }
        line = end + 1;
    }
}

static void sync_pe_manifest_all(const char *manifest)
{
    static pthread_mutex_t manifest_lock = PTHREAD_MUTEX_INITIALIZER;
    static char seen_path[4096];
    static int manifest_fd = -1;
    static dev_t seen_dev;
    static ino_t seen_ino;
    static off_t seen_offset;
    struct stat status;

    pthread_mutex_lock(&manifest_lock);
    if (strcmp(seen_path, manifest)) {
        if (manifest_fd >= 0) close(manifest_fd);
        manifest_fd = -1;
        snprintf(seen_path, sizeof(seen_path), "%s", manifest);
        seen_dev = 0;
        seen_ino = 0;
        seen_offset = 0;
    }
    if (manifest_fd < 0) {
        manifest_fd = open(manifest, O_RDONLY | O_CLOEXEC);
    }
    if (manifest_fd < 0 || fstat(manifest_fd, &status) ||
        !S_ISREG(status.st_mode) || status.st_size < 0 ||
        (uintmax_t)status.st_size > G_MAXSIZE - 1) {
        pthread_mutex_unlock(&manifest_lock);
        return;
    }
    if (seen_dev != status.st_dev || seen_ino != status.st_ino ||
        seen_offset > status.st_size) {
        seen_dev = status.st_dev;
        seen_ino = status.st_ino;
        seen_offset = 0;
    }
    size_t available = status.st_size - seen_offset;
    if (!available) {
        pthread_mutex_unlock(&manifest_lock);
        return;
    }
    char *buffer = g_try_malloc(available + 1);
    if (!buffer) {
        pthread_mutex_unlock(&manifest_lock);
        return;
    }
    size_t bytes = 0;
    while (bytes < available) {
        ssize_t count = pread(manifest_fd, buffer + bytes, available - bytes,
                              seen_offset + bytes);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        bytes += count;
    }
    size_t complete = bytes;
    while (complete > 0 && buffer[complete - 1] != '\n') {
        complete--;
    }
    if (complete) {
        process_pe_manifest_lines(buffer, complete, 0, false);
        seen_offset += complete;
    }
    g_free(buffer);
    pthread_mutex_unlock(&manifest_lock);
}

static void sync_pe_manifest(uint64_t guest_pc, bool filter_pc)
{
    const char *manifest = pe_manifest_path();

    if (!manifest || !*manifest) {
        return;
    }
    if (!filter_pc) {
        sync_pe_manifest_all(manifest);
        return;
    }
    int manifest_fd = open(manifest, O_RDONLY | O_CLOEXEC);
    struct stat status;
    if (manifest_fd < 0 || fstat(manifest_fd, &status) ||
        !S_ISREG(status.st_mode) || status.st_size <= 0 ||
        (uintmax_t)status.st_size > G_MAXSIZE - 1) {
        if (manifest_fd >= 0) close(manifest_fd);
        return;
    }
    size_t available = status.st_size;
    char *buffer = g_try_malloc(available + 1);
    if (!buffer) {
        close(manifest_fd);
        return;
    }
    size_t bytes = 0;
    while (bytes < available) {
        ssize_t count = pread(manifest_fd, buffer + bytes, available - bytes,
                              bytes);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        bytes += count;
    }
    close(manifest_fd);
    if (!bytes) {
        g_free(buffer);
        return;
    }
    size_t complete = bytes;
    while (complete > 0 && buffer[complete - 1] != '\n') {
        complete--;
    }
    if (!complete) {
        g_free(buffer);
        return;
    }
    process_pe_manifest_lines(buffer, complete, guest_pc, filter_pc);
    g_free(buffer);
}

void latc_aot_v2_note_mmap(int fd, uint64_t guest_start,
                           uint64_t mapping_size, uint64_t file_offset)
{
    if (!latc_aot_v2_mapping_enabled()) {
        close(fd);
        return;
    }
    if (cold_path_marks) {
        Elf64_Ehdr header;
        if (pread(fd, &header, sizeof(header), 0) == sizeof(header) &&
            !memcmp(header.e_ident, ELFMAG, SELFMAG) &&
            header.e_ident[EI_CLASS] == ELFCLASS64 &&
            header.e_ident[EI_DATA] == ELFDATA2LSB && header.e_machine == EM_X86_64 &&
            (header.e_type == ET_DYN || header.e_type == ET_EXEC)) {
            mark_cold_path(fd);
        }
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
    LatGuestPeTrackerV2 *tracker = atomic_load_explicit(&pe_tracker,
                                                       memory_order_relaxed);
    /* Keep provenance across permission changes; reactivation still verifies
     * every code byte against the original content identity.
     */
    if (tracker && reason != LATC_AOT_V2_INVALIDATE_PROTECTION &&
        reason != LATC_AOT_V2_INVALIDATE_CODE_WRITE) {
        lat_guest_pe_tracker_remove_range_v2(tracker, guest_start,
                                             mapping_size);
    }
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
        LatAotV2PeSourceMapping **link = &pe_source_mappings;
        while (*link) {
            LatAotV2PeSourceMapping *source = *link;
            if (guest_start >= source->guest_start + source->mapping_size ||
                guest_end <= source->guest_start) {
                link = &source->next;
                continue;
            }
            *link = source->next;
            close(source->fd);
            g_free(source);
        }
        link = &pe32_header_mappings;
        while (*link) {
            LatAotV2PeSourceMapping *source = *link;
            if (guest_start >= source->header_end || guest_end <= source->guest_start) {
                link = &source->next;
                continue;
            }
            *link = source->next;
            close(source->fd);
            g_free(source);
        }
        atomic_store_explicit(&pe32_headers_pending, pe32_header_mappings != NULL,
                              memory_order_release);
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
        if (runtime->stats) {
            size_t previous_live = atomic_fetch_sub_explicit(
                &runtime->stats->live_instances, 1, memory_order_acq_rel);
            if (previous_live == 1) {
                atomic_store_explicit(&runtime->stats->state,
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
           (version == 6 || version == 7);
}

static GPtrArray *read_module_manifest(const char *cache,
                                       const char source_hex[65],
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
        runtime->stats = NULL;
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
    runtime_instance->instance.pe32_rebased = module->loaded.pe32_rebase_tbs &&
        module->pe_config && load_bias != module->pe_config->preferred_base;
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

typedef struct LatVerifiedSingleModule {
    LatSingleCurrent current;
    LatAotExpectedV2 expected;
    LatAotVerifiedTbRangeV2 tb_range;
    struct stat module_before;
    bool identity_hit;
    int fd;
} LatVerifiedSingleModule;

static int inspect_single_module(const char *cache,
                                 const uint8_t source_sha256[32],
                                 LatVerifiedSingleModule *verified,
                                 char *error, size_t error_size)
{
    if (!single_config_ready) {
        snprintf(error, error_size, "effective single-generation configuration unavailable");
        return -1;
    }
    LatTranslationConfig build;
    if (lat_translation_config_init(&build, LATC_BUILD_ID,
                                     LAT_CONFIG_ABI_X86_64, 1, error, error_size)) {
        return -1;
    }
    int dir = open(cache, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) {
        if (errno == ENOENT) return 0;
        snprintf(error, error_size, "cannot open read-only AOT cache: %s", strerror(errno));
        return -1;
    }
    LatSingleCurrent current;
    int result = lat_single_current_read(dir, source_sha256, &current);
    if (result) {
        close(dir);
        if (result == 1) return 0;
        snprintf(error, error_size, "invalid single-generation manifest");
        return -1;
    }
    if (memcmp(current.build_id, build.build_id, sizeof(build.build_id)) ||
        memcmp(current.config_sha256, single_config_digest, sizeof(single_config_digest))) {
        close(dir);
        snprintf(error, error_size, "single-generation build or configuration mismatch");
        return -1;
    }
    int fd = lat_single_current_open_module(dir, source_sha256, &current);
    int saved_errno = errno;
    close(dir);
    if (fd < 0) {
        snprintf(error, error_size, "cannot open single-generation module: %s",
                 strerror(saved_errno));
        return -1;
    }
    LatAotExpectedV2 expected = { .available_features = available_aot_features() };
    memcpy(expected.source_sha256, source_sha256, sizeof(expected.source_sha256));
    digest_bytes(LATC_BUILD_ID, strlen(LATC_BUILD_ID), expected.codegen_id);
    LatAotModuleInfoV2 metadata;
    LatAotVerifiedTbRangeV2 tb_range = {0};
    struct stat module_before = {0};
    uint8_t cached_digest[32];
    bool identity_hit = trusted_cache_identities &&
        !fstat(fd, &module_before) &&
        lat_guest_cached_digest_v2(cache, &module_before, true, cached_digest) &&
        !memcmp(cached_digest, current.module_sha256, sizeof(cached_digest));
    if (identity_hit) {
        result = lat_aot_v2_module_inspect_single_preverified_fd(fd, &expected,
            current.module_sha256, cached_digest, current.config_sha256,
            current.sequence, &metadata, NULL, &tb_range, error, error_size);
    } else {
        result = lat_aot_v2_module_inspect_single_fd(fd, &expected,
            current.module_sha256, current.config_sha256, current.sequence,
            &metadata, NULL, error, error_size);
    }
    if (result) {
        close(fd);
        return -1;
    }
    if (identity_hit) {
        struct stat module_after;
        if (fstat(fd, &module_after) ||
            !lat_guest_pe_same_file_v2(&module_before, &module_after)) {
            close(fd);
            snprintf(error, error_size, "preverified native module changed during inspection");
            errno = ESTALE;
            return -1;
        }
    }
    *verified = (LatVerifiedSingleModule) {
        .current = current,
        .expected = expected,
        .tb_range = tb_range,
        .module_before = module_before,
        .identity_hit = identity_hit,
        .fd = fd,
    };
    return 1;
}

static int open_inspected_single_module(const char *cache,
                                        const LatVerifiedSingleModule *verified,
                                        LatAotV2RuntimeModule **prepared,
                                        bool *trusted_identity,
                                        char *error, size_t error_size)
{
    int fd = verified->fd;
    bool identity_hit = verified->identity_hit;
    LatAotV2RuntimeModule *module = g_new0(LatAotV2RuntimeModule, 1);
    const LatAotVerifiedTbRangeV2 *verified_tb =
        identity_hit && verified->tb_range.size ? &verified->tb_range : NULL;
    if (lat_aot_v2_module_open_verified_tb_fd(fd, &verified->expected, verified_tb,
            &module->loaded, error, error_size)) {
        g_free(module);
        return -1;
    }
    if (verified_tb) {
        struct stat loaded_stat;
        if (fstat(fd, &loaded_stat) ||
            !lat_guest_pe_same_file_v2(&verified->module_before, &loaded_stat)) {
            dlclose(module->loaded.dl_handle);
            close(fd);
            g_free(module);
            snprintf(error, error_size, "preverified native module changed during load");
            errno = ESTALE;
            return -1;
        }
    }
    if (identity_hit) {
        module->pe_bounds_identity = verified->module_before;
    }
    module->path = g_build_filename(cache, verified->current.module, NULL);
    *trusted_identity = identity_hit;
    *prepared = module;
    return 1;
}

static int prepare_single_module(const char *cache,
                                 const uint8_t source_sha256[32],
                                 LatAotV2RuntimeModule **prepared,
                                 bool *trusted_identity,
                                 char *error, size_t error_size)
{
    LatVerifiedSingleModule verified;
    int result = inspect_single_module(cache, source_sha256, &verified,
                                       error, error_size);
    if (result <= 0) {
        return result;
    }
    return open_inspected_single_module(cache, &verified, prepared,
                                        trusted_identity, error, error_size);
}

static int publish_single_module(LatAotV2RuntimeModule *module,
                                 bool trusted_identity,
                                 bool legacy_fast_cache, bool pe_image,
                                 char *error, size_t error_size)
{
    if (pe_image) {
        module->pe_config = prepare_pe_config(module);
        if (!module->pe_config) {
            snprintf(error, error_size, "invalid AOT PE configuration metadata");
            errno = ENOEXEC;
            goto failed;
        }
    }
    if (register_host_module(module)) {
        snprintf(error, error_size, "cannot index read-only AOT module: %s", strerror(errno));
        goto failed;
    }
    module->legacy_fast_cache = legacy_fast_cache;
    module->pe_bounds_identity_valid = pe_image && trusted_identity;
    module->next = runtime_modules;
    runtime_modules = module;
    if (trusted_identity) {
        atomic_fetch_add_explicit(&native_module_identity_hits, 1, memory_order_relaxed);
    }
    return 1;
failed:
    dlclose(module->loaded.dl_handle);
    close(module->loaded.backing_fd);
    g_free(module->path);
    g_free(module);
    return -1;
}

static int load_single_module(const char *cache, const uint8_t source_sha256[32],
                              bool legacy_fast_cache, bool pe_image,
                              char *error, size_t error_size)
{
    LatAotV2RuntimeModule *prepared;
    bool trusted_identity;
    int result = prepare_single_module(cache, source_sha256, &prepared,
                                        &trusted_identity, error, error_size);
    if (result <= 0) {
        return result;
    }
    return publish_single_module(prepared, trusted_identity, legacy_fast_cache,
                                 pe_image, error, error_size);
}

static int load_cached_modules(const uint8_t source_sha256[32],
                                bool legacy_fast_cache,
                                bool pe_image,
                                char *error, size_t error_size)
{
    const char *cache = lat_aot_cache_path();
    if (!cache || !*cache) {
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
    if (!module && (lat_aot_read_only() || lat_aot_single_generation_cold())) {
        return load_single_module(cache, source_sha256, legacy_fast_cache,
                                pe_image, error, error_size);
    }
    if (!module) {
        char source_hex[65];
        digest_hex(source_sha256, source_hex);
        LatAotExpectedV2 expected = {0};
        memcpy(expected.source_sha256, source_sha256,
               sizeof(expected.source_sha256));
        digest_bytes(LATC_BUILD_ID, strlen(LATC_BUILD_ID),
                     expected.codegen_id);
        expected.available_features = available_aot_features();
        for (unsigned int attempt = 0; attempt < 2; attempt++) {
            GPtrArray *basenames = read_module_manifest(
                cache, source_hex, error, error_size);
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
                if (pe_image) {
                    module->pe_config = prepare_pe_config(module);
                    if (!module->pe_config) {
                        snprintf(error, error_size,
                                 "invalid AOT PE configuration metadata");
                        dlclose(module->loaded.dl_handle);
                        close(module->loaded.backing_fd);
                        g_free(module);
                        g_free(path);
                        g_ptr_array_free(basenames, TRUE);
                        errno = ENOEXEC;
                        return -1;
                    }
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
                                     info->load_bias == 0, false,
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
                (info->initial_exec_reservation && (flags & PAGE_ANON)) ||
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

static int verify_initial_exec_reservation(int fd,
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
        /* Keep the code source when the loader replaces the reservation tail. */
        source->mapping_size = info->exec_ranges[0].end - source->guest_start;
        source->reservation_origin = true;
        return 0;
    }
    errno = ENOEXEC;
    return -1;
}

static bool pe_file_unchanged(const LatAotV2PeSourceMapping *source)
{
    struct stat current;

    return !fstat(source->fd, &current) &&
           lat_guest_pe_same_file_v2(&source->file_stat, &current);
}

static bool pe_page_is_readonly_code(uint64_t page)
{
    uint32_t flags = page_get_flags(page);
    return (flags & (PAGE_READ | PAGE_EXEC)) == (PAGE_READ | PAGE_EXEC) &&
           !(flags & PAGE_WRITE);
}

static bool pe_base_relocation_width(uint16_t type, size_t *width)
{
    switch (type) {
    case 0:
        *width = 0;
        return true;
    case 3:
        *width = sizeof(uint32_t);
        return true;
    case 10:
        *width = sizeof(uint64_t);
        return true;
    default:
        return false;
    }
}

static bool apply_pe_base_relocations(const LatAotV2PeSourceMapping *source,
                                      const LatPeImageV2 *image,
                                      uint64_t chunk_rva, size_t count,
                                      const uint8_t *file_bytes,
                                      uint8_t *expected_bytes)
{
    uint64_t delta = source->info.guest_base - image->preferred_base;
    memcpy(expected_bytes, file_bytes, count);
    if (!delta || !image->relocation_size) {
        return true;
    }
    if (image->relocation_size < 8) {
        return false;
    }

    uint64_t cursor = 0;
    while (cursor + 8 <= image->relocation_size) {
        uint64_t header_offset;
        uint8_t header[8];
        if (!lat_pe_image_data_offset_v2(
                image, (uint64_t)image->relocation_rva + cursor,
                sizeof(header), &header_offset) ||
            pread(source->fd, header, sizeof(header), header_offset) !=
                sizeof(header)) {
            return false;
        }
        uint32_t page_rva = ldl_le_p(header);
        uint32_t block_size = ldl_le_p(header + 4);
        if (!page_rva && !block_size) {
            break;
        }
        if (block_size < sizeof(header) || (block_size & 1) ||
            block_size > image->relocation_size - cursor) {
            return false;
        }
        for (uint32_t entry = sizeof(header); entry < block_size;
             entry += sizeof(uint16_t)) {
            uint64_t entry_offset;
            uint16_t descriptor;
            if (!lat_pe_image_data_offset_v2(
                    image, (uint64_t)image->relocation_rva + cursor + entry,
                    sizeof(descriptor), &entry_offset) ||
                pread(source->fd, &descriptor, sizeof(descriptor),
                      entry_offset) != sizeof(descriptor)) {
                return false;
            }
            descriptor = GUINT16_FROM_LE(descriptor);
            uint16_t type = descriptor >> 12;
            uint32_t target_rva = page_rva + (descriptor & 0xfff);
            size_t width;
            if (!pe_base_relocation_width(type, &width)) {
                return false;
            }
            if (!width || target_rva > UINT32_MAX - width) {
                continue;
            }
            uint64_t target_end = (uint64_t)target_rva + width;
            uint64_t chunk_end = chunk_rva + count;
            if (target_end <= chunk_rva || target_rva >= chunk_end) {
                continue;
            }
            uint64_t data_offset;
            uint8_t raw[sizeof(uint64_t)];
            if (!lat_pe_image_data_offset_v2(image, target_rva, width,
                                             &data_offset) ||
                pread(source->fd, raw, width, data_offset) != (ssize_t)width) {
                return false;
            }
            uint8_t relocated[sizeof(uint64_t)];
            memcpy(relocated, raw, width);
            if (type == 3) {
                stl_le_p(relocated, ldl_le_p(raw) + (uint32_t)delta);
            } else {
                stq_le_p(relocated, ldq_le_p(raw) + delta);
            }
            uint64_t copy_begin = MAX(target_rva, chunk_rva);
            uint64_t copy_end = MIN(target_end, chunk_end);
            memcpy(expected_bytes + (copy_begin - chunk_rva),
                   relocated + (copy_begin - target_rva),
                   copy_end - copy_begin);
        }
        cursor += block_size;
    }
    return true;
}

typedef struct LatPeHighlowCheck {
    LatPeHighlowCursorV2 cursor;
    uint32_t next_rva;
    int state;
} LatPeHighlowCheck;

static bool match_pe32_relocated_chunk(int fd, const LatPeImageV2 *image,
                                      LatPeHighlowCheck *check, uint32_t delta,
                                      uint64_t rva, size_t count,
                                      const uint8_t *file, const uint8_t *live,
                                      uint8_t *expected)
{
    const uint64_t end = rva + count;
    while (check->state > 0 && (uint64_t)check->next_rva + 4 <= rva) {
        check->state = lat_pe_highlow_next_v2(&check->cursor, &check->next_rva);
    }
    if (check->state <= 0 || check->next_rva >= end) {
        return check->state >= 0 && !memcmp(file, live, count);
    }
    memcpy(expected, file, count);
    while (check->state > 0 && check->next_rva < end) {
        uint64_t start = check->next_rva;
        uint64_t fixup_end = start + sizeof(uint32_t);
        if (start >= rva && fixup_end <= end) {
            size_t offset = start - rva;
            stl_le_p(expected + offset, ldl_le_p(file + offset) + delta);
        } else {
            uint8_t raw[sizeof(uint32_t)];
            uint64_t offset;
            if (!lat_pe_image_data_offset_v2(image, start, sizeof(raw), &offset) ||
                pread(fd, raw, sizeof(raw), offset) != sizeof(raw)) {
                return false;
            }
            stl_le_p(raw, ldl_le_p(raw) + delta);
            uint64_t first = MAX(rva, start);
            uint64_t last = MIN(end, fixup_end);
            memcpy(expected + (first - rva), raw + (first - start), last - first);
        }
        if (fixup_end > end) {
            break;
        }
        check->state = lat_pe_highlow_next_v2(&check->cursor, &check->next_rva);
    }
    return check->state >= 0 && !memcmp(expected, live, count);
}

static bool mapped_pe_bytes_match(const LatAotV2PeSourceMapping *source)
{
    uint8_t file_bytes[16 * 1024], guest_bytes[16 * 1024];
    uint8_t expected_bytes[16 * 1024];
    const LatGuestPeInfoV2 *info = &source->info;
    LatPeImageV2 image;
    bool image_loaded = false;
    bool rebased_pe32 = info->machine == LAT_PE_MACHINE_I386 &&
                        info->guest_base != info->preferred_base;
    g_autofree uint8_t *relocations = NULL;
    LatPeHighlowCheck highlow = {0};

    assert(have_mmap_lock());
    if (!pe_file_unchanged(source)) {
        if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
            fprintf(stderr, "latx: PE mapping validation failed reason=file-changed\n");
        }
        return false;
    }
    if (!mapped_pe_header_matches(info)) {
        if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
            fprintf(stderr, "latx: PE mapping validation failed reason=header\n");
        }
        return false;
    }
    if (source->image_view || rebased_pe32) {
        if (lat_pe_image_read_x86_fd_v2(source->fd, &image, NULL, 0)) {
            if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
                fprintf(stderr,
                        "latx: PE mapping validation failed reason=image\n");
            }
            return false;
        }
        image_loaded = true;
    }
    if (rebased_pe32) {
        uint64_t offset;
        if (image.relocation_size < 8 ||
            !lat_pe_image_data_offset_v2(&image, image.relocation_rva,
                                         image.relocation_size, &offset) ||
            !(relocations = g_try_malloc(image.relocation_size)) ||
            pread(source->fd, relocations, image.relocation_size, offset) !=
                image.relocation_size ||
            !lat_pe_highlow_begin_v2(&highlow.cursor, &image, relocations,
                                     image.relocation_size)) {
            return false;
        }
        highlow.state = lat_pe_highlow_next_v2(&highlow.cursor, &highlow.next_rva);
    }
    for (uint16_t i = 0; i < info->exec_range_count; i++) {
        uint64_t begin = info->exec_ranges[i].begin;
        uint64_t end = info->exec_ranges[i].end;
        if (rebased_pe32 && i && begin < info->exec_ranges[i - 1].end) {
            return false;
        }
        if (begin < source->guest_start ||
            end > source->guest_start + source->mapping_size) {
            if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
                fprintf(stderr,
                        "latx: PE mapping validation failed reason=range "
                        "begin=0x%llx end=0x%llx map=0x%llx-0x%llx\n",
                        (unsigned long long)begin,
                        (unsigned long long)end,
                        (unsigned long long)source->guest_start,
                        (unsigned long long)(source->guest_start +
                                             source->mapping_size));
            }
            return false;
        }
        for (uint64_t page = begin & TARGET_PAGE_MASK;
             page < end; page += TARGET_PAGE_SIZE) {
            if (!pe_page_is_readonly_code(page)) {
                if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
                    fprintf(stderr,
                            "latx: PE mapping validation failed reason=flags "
                            "page=0x%llx flags=0x%x\n",
                            (unsigned long long)page, page_get_flags(page));
                }
                return false;
            }
        }
        uint64_t file_cursor;
        if (source->image_view) {
            uint64_t file_offset;
            size_t available;
            if (begin < info->guest_base ||
                !lat_pe_image_exec_offset_v2(
                    &image, begin - info->guest_base,
                    &file_offset, &available) ||
                end - begin > available) {
                if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
                    fprintf(stderr,
                            "latx: PE mapping validation failed reason=offset "
                            "begin=0x%llx\n", (unsigned long long)begin);
                }
                return false;
            }
            file_cursor = file_offset;
        } else {
            file_cursor = source->file_offset + (begin - source->guest_start);
        }
        for (uint64_t guest = begin; guest < end;) {
            size_t count = MIN(sizeof(file_bytes), end - guest);
            if (pread(source->fd, file_bytes, count, file_cursor) !=
                    (ssize_t)count ||
                !read_mapped_guest_bytes(guest, guest_bytes, count)) {
                return false;
            }
            if (rebased_pe32) {
                if (!match_pe32_relocated_chunk(source->fd, &image, &highlow,
                        info->guest_base - info->preferred_base,
                        guest - info->guest_base, count,
                        file_bytes, guest_bytes, expected_bytes)) {
                    if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
                        fprintf(stderr, "latx: PE mapping validation failed "
                            "reason=pe32-relocated-bytes pid=%d rva=0x%llx\n",
                            getpid(), (unsigned long long)(guest - info->guest_base));
                    }
                    return false;
                }
                guest += count;
                file_cursor += count;
                continue;
            }
            if (!memcmp(file_bytes, guest_bytes, count)) {
                guest += count;
                file_cursor += count;
                continue;
            }
            if (info->machine == LAT_PE_MACHINE_I386) {
                return false;
            }
            if (!image_loaded) {
                if (lat_pe_image_read_fd_v2(source->fd, &image, NULL, 0)) {
                    return false;
                }
                image_loaded = true;
            }
            if (!apply_pe_base_relocations(
                    source, &image, guest - info->guest_base, count,
                    file_bytes, expected_bytes)) {
                return false;
            }
            if (memcmp(expected_bytes, guest_bytes, count)) {
                bool accepted = true;
                size_t rejected = SIZE_MAX;
                for (size_t offset = 0; offset < count;) {
                    if (expected_bytes[offset] == guest_bytes[offset]) {
                        offset++;
                        continue;
                    }
                    uint64_t target;
                    if (offset + LAT_PE_RUNTIME_JUMP_SIZE > count ||
                        !read_pe_runtime_jump_pattern(guest + offset, &target)) {
                        accepted = false;
                        rejected = offset;
                        break;
                    }
                    offset += LAT_PE_RUNTIME_JUMP_SIZE;
                }
                if (accepted) {
                    guest += count;
                    file_cursor += count;
                    continue;
                }
                if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
                    size_t offset = rejected != SIZE_MAX ? rejected : 0;
                    while (offset < count &&
                           expected_bytes[offset] == guest_bytes[offset]) {
                        offset++;
                    }
                    char digest[65];
                    char file_hex[25] = "short", guest_hex[25] = "short";
                    if (offset + 8 <= count) {
                        for (size_t i = 0; i < 8; i++) {
                            snprintf(file_hex + i * 3, 4, "%02x%s",
                                     expected_bytes[offset + i],
                                     i == 7 ? "" : " ");
                            snprintf(guest_hex + i * 3, 4, "%02x%s",
                                     guest_bytes[offset + i],
                                     i == 7 ? "" : " ");
                        }
                    }
                    digest_hex(info->source_sha256, digest);
                    fprintf(stderr,
                            "latx: PE mapping validation failed reason=bytes "
                            "pid=%d source=%s rva=0x%llx file=%s guest=%s\n",
                            getpid(), digest,
                            (unsigned long long)(guest - info->guest_base + offset),
                            file_hex, guest_hex);
                }
                return false;
            }
            guest += count;
            file_cursor += count;
        }
    }
    while (highlow.state > 0) {
        highlow.state = lat_pe_highlow_next_v2(&highlow.cursor, &highlow.next_rva);
    }
    return highlow.state >= 0 && pe_file_unchanged(source);
}

static gint compare_guest_ranges(gconstpointer left, gconstpointer right)
{
    const LatAotGuestRangeV2 *a = left;
    const LatAotGuestRangeV2 *b = right;
    if (a->begin != b->begin) return a->begin < b->begin ? -1 : 1;
    if (a->end != b->end) return a->end < b->end ? -1 : 1;
    return 0;
}

static bool same_pe_mapping_image(const LatAotV2PeSourceMapping *left,
                                  const LatAotV2PeSourceMapping *right)
{
    return left->info.guest_base == right->info.guest_base &&
        !memcmp(left->info.source_sha256, right->info.source_sha256, 32);
}

static bool collect_live_pe_exec_ranges_locked(
    const LatAotV2PeSourceMapping *source, LatAotGuestRangeV2 *ranges,
    size_t capacity, size_t *range_count, const char **reason)
{
    GArray *collected = g_array_new(FALSE, FALSE, sizeof(LatAotGuestRangeV2));
    bool valid = true;

    assert(have_mmap_lock());
    *range_count = 0;
    *reason = "no-live-mapping";
    for (LatAotV2PeSourceMapping *candidate = pe_source_mappings; candidate;
         candidate = candidate->next) {
        if (!same_pe_mapping_image(candidate, source)) {
            continue;
        }
        if (!mapped_pe_bytes_match(candidate)) {
            valid = false;
            *reason = "mapped-bytes-mismatch";
            continue;
        }
        for (uint16_t i = 0; i < candidate->info.exec_range_count; i++) {
            LatAotGuestRangeV2 range = {
                .begin = candidate->info.exec_ranges[i].begin,
                .end = candidate->info.exec_ranges[i].end,
            };
            g_array_append_val(collected, range);
        }
    }
    if (!valid || !collected->len) {
        g_array_free(collected, TRUE);
        return false;
    }
    g_array_sort(collected, compare_guest_ranges);
    for (guint i = 0; i < collected->len; i++) {
        LatAotGuestRangeV2 range = g_array_index(
            collected, LatAotGuestRangeV2, i);
        if (*range_count && range.begin <= ranges[*range_count - 1].end) {
            ranges[*range_count - 1].end = MAX(
                ranges[*range_count - 1].end, range.end);
        } else if (*range_count < capacity) {
            ranges[(*range_count)++] = range;
        } else {
            *reason = "too-many-exec-ranges";
            g_array_free(collected, TRUE);
            return false;
        }
    }
    g_array_free(collected, TRUE);
    *reason = NULL;
    return true;
}

static bool pe_retry_current_missing(const uint8_t digest[32])
{
    const char *cache = lat_aot_cache_path();
    if (!cache || !*cache ||
        !(lat_aot_read_only() || lat_aot_single_generation_cold()) ||
        find_runtime_module(digest)) {
        return false;
    }

    int dir = open(cache, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) {
        return errno == ENOENT;
    }
    LatSingleCurrent current;
    int result = lat_single_current_read(dir, digest, &current);
    close(dir);
    return result == 1;
}

static int retry_register_pe_source_for_pc(uint64_t guest_pc, uint32_t cflags)
{
    bool mmap_held = have_mmap_lock();
    int result = 0;

    if (!mmap_held) {
        mmap_lock();
    }
    pthread_mutex_lock(&elf_tracker_lock);
    for (LatAotV2PeSourceMapping *source = pe_source_mappings; source;
         source = source->next) {
        bool contains_pc = false;
        for (uint16_t i = 0; i < source->info.exec_range_count; i++) {
            const LatGuestPeRangeV2 *range = &source->info.exec_ranges[i];
            if (guest_pc >= range->begin && guest_pc < range->end) {
                contains_pc = true;
                break;
            }
        }
        if (!contains_pc) {
            continue;
        }
        if (source->current_missing_until &&
            g_get_monotonic_time() < source->current_missing_until) {
            continue;
        }
        /* A missing TB should remain a cheap JIT fallback. Mapping changes
         * invalidate the active instance before another full byte check.
         */
        if (pe_source_has_active_instance_locked(source)) {
            break;
        }
        /* A different PE can be absent from a sparse cache. Check publication
         * before comparing every mapped byte on each new dispatch miss.
         */
        if (pe_retry_current_missing(source->info.source_sha256)) {
            /* Throttle only confirmed publication misses in read-only mode.
             * A separate publisher may make the module visible later. */
            if (lat_aot_read_only()) {
                source->current_missing_until = g_get_monotonic_time() +
                                                G_TIME_SPAN_SECOND / 10;
            }
            continue;
        }
        source->current_missing_until = 0;
        bool rebased_pe32 = source->info.machine == LAT_PE_MACHINE_I386 &&
                            source->info.guest_base != source->info.preferred_base;
        if (rebased_pe32) {
            LatAotV2RuntimeModule *module =
                find_runtime_module(source->info.source_sha256);
            if (module && !(module->loaded.descriptor->module_flags &
                            LAT_AOT_MODULE_PE32_REBASE_SAFE) && !module->loaded.pe32_rebase_tbs) {
                continue;
            }
            /* Registration verifies the full relocated view before publishing
             * an instance; do not rescan it here just to retry registration.
             */
        } else if (!mapped_pe_bytes_match(source)) {
            continue;
        }
        result = register_pe_source_locked(source, cflags);
        break;
    }
    pthread_mutex_unlock(&elf_tracker_lock);
    if (!mmap_held) {
        mmap_unlock();
    }
    return result;
}

static inline bool pe_module_live_config_matches(
    const LatAotV2RuntimeModule *module, CPUState *cpu, uint32_t cflags)
{
    if (!cpu || !(cflags & CF_PARALLEL) || !module->pe_config_header_valid) {
        return false;
    }
    if (cached_disable_jrra_stack &&
        !(module->loaded.descriptor->module_flags & LAT_AOT_MODULE_PE32)) {
        return true;
    }
    return module->pe_live_config_valid &&
        latx_translation_config_matches_live(cpu->env_ptr, cflags,
                                             &module->pe_live_config,
                                             module->pe_startup_config_matched);
}

static bool pe_module_config_matches(const LatAotV2RuntimeModule *module,
                                     CPUState *cpu, uint32_t cflags,
                                     uint64_t preferred_base)
{
    return module->pe_config &&
        module->pe_config->preferred_base == preferred_base &&
        pe_module_live_config_matches(module, cpu, cflags);
}

static int reject_pe_registration(const LatAotV2PeSourceMapping *source,
                                  const char *reason)
{
    if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
        char digest[65];
        digest_hex(source->info.source_sha256, digest);
        fprintf(stderr,
                "latx: AOT v2 PE registration rejected pid=%d source=%s "
                "reason=%s errno=%d\n", getpid(), digest, reason, errno);
    }
    return 0;
}

static bool pe_source_has_active_instance_locked(
    const LatAotV2PeSourceMapping *source)
{
    const LatGuestPeInfoV2 *info = &source->info;

    if (!info->exec_range_count) {
        return false;
    }
    for (LatAotV2RuntimeInstance *runtime = runtime_instances; runtime;
         runtime = runtime->next) {
        LatAotV2RuntimeModule *module = runtime->runtime_module;
        if (!module || !module->pe_config ||
            memcmp(module->loaded.note.source_sha256,
                   info->source_sha256, 32) ||
            !atomic_load_explicit(&runtime->instance.active,
                                  memory_order_acquire)) {
            continue;
        }
        for (uint16_t i = 0; i < info->exec_range_count; i++) {
            for (uint32_t j = 0;
                 j < runtime->instance.exec_range_count; j++) {
                if (info->exec_ranges[i].begin <
                        runtime->instance.exec_ranges[j].end &&
                    info->exec_ranges[i].end >
                        runtime->instance.exec_ranges[j].begin) {
                    return true;
                }
            }
        }
    }
    return false;
}

typedef struct LatAotV2PeModulePreparation {
    const char *cache;
    uint8_t source_digest[32];
    LatAotV2RuntimeModule *module;
    bool trusted_identity;
    int result;
    int error_number;
    char error[256];
} LatAotV2PeModulePreparation;

static void *prepare_pe_module_worker(void *opaque)
{
    LatAotV2PeModulePreparation *job = opaque;
    job->result = prepare_single_module(job->cache, job->source_digest,
                                          &job->module, &job->trusted_identity,
                                          job->error, sizeof(job->error));
    job->error_number = errno;
    return NULL;
}

static bool create_pe_prepare_thread(pthread_t *thread,
                                     void *(*worker)(void *), void *job)
{
    sigset_t blocked, previous;
    sigfillset(&blocked);
    sigdelset(&blocked, SIGSEGV);
    sigdelset(&blocked, SIGBUS);
    sigdelset(&blocked, SIGFPE);
    sigdelset(&blocked, SIGILL);
    if (pthread_sigmask(SIG_SETMASK, &blocked, &previous)) {
        return false;
    }
    int result = pthread_create(thread, NULL, worker, job);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return result == 0;
}

static bool start_pe_module_preparation(const LatAotV2PeSourceMapping *source,
                                        LatAotV2PeModulePreparation *job,
                                        pthread_t *thread)
{
    const char *cache = lat_aot_cache_path();
    if (!lat_aot_read_only() || aot_v2_collect_only || !single_config_ready ||
        source->file_stat.st_size < LAT_PE_PREPARATION_MIN_SIZE || !cache || !*cache ||
        find_runtime_module(source->info.source_sha256) || ensure_registry()) {
        return false;
    }
    job->cache = cache;
    memcpy(job->source_digest, source->info.source_sha256, sizeof(job->source_digest));
    return create_pe_prepare_thread(thread, prepare_pe_module_worker, job);
}

static bool pe_mapping_files_unchanged_locked(
    const LatAotV2PeSourceMapping *source)
{
    for (const LatAotV2PeSourceMapping *candidate = pe_source_mappings;
         candidate; candidate = candidate->next) {
        if (same_pe_mapping_image(candidate, source) &&
            !pe_file_unchanged(candidate)) {
            return false;
        }
    }
    return true;
}

static void *pe_pipeline_worker(void *opaque)
{
    LatPeModulePipeline *p = opaque;
    LatVerifiedSingleModule verified;
    p->result = inspect_single_module(p->cache, p->digest, &verified,
                                      p->error, sizeof(p->error));
    p->error_number = errno;
    /* A stat-keyed hint may only drive file inspection. The guest thread
     * authorizes opening the module once it has verified the source bytes.
     */
    qemu_sem_wait(&p->gate);
    if (p->result > 0) {
        if (!p->allow_open) {
            close(verified.fd);
        } else {
            p->result = open_inspected_single_module(
                p->cache, &verified, &p->module, &p->trusted_identity,
                p->error, sizeof(p->error));
            p->error_number = errno;
        }
    }
    return NULL;
}

static void start_pe_pipeline(const struct stat *st, LatPeModulePipeline *p)
{
    if (!trusted_cache_identities || aot_v2_collect_only || !single_config_ready ||
        st->st_size < LAT_PE_PREPARATION_MIN_SIZE) {
        return;
    }
    p->cache = lat_aot_cache_path();
    if (!lat_guest_pe_preparation_hint_v2(p->cache, st, p->digest)) {
        return;
    }
    pthread_mutex_lock(&elf_tracker_lock);
    bool loaded = find_runtime_module(p->digest) != NULL;
    pthread_mutex_unlock(&elf_tracker_lock);
    if (loaded) {
        return;
    }
    qemu_sem_init(&p->gate, 0);
    p->started = create_pe_prepare_thread(&p->thread, pe_pipeline_worker, p);
    if (!p->started) {
        qemu_sem_destroy(&p->gate);
    }
}

static void join_pe_pipeline(LatPeModulePipeline *p)
{
    if (pthread_join(p->thread, NULL)) {
        abort();
    }
    qemu_sem_destroy(&p->gate);
    p->started = false;
}

static void discard_pe_pipeline(LatPeModulePipeline *p)
{
    int saved_errno = errno;
    qemu_sem_post(&p->gate);
    join_pe_pipeline(p);
    errno = saved_errno;
}

static int register_pe_source_with_pipeline(LatAotV2PeSourceMapping *source,
                                            uint32_t cflags,
                                            LatPeModulePipeline *pipeline)
{
    const LatGuestPeInfoV2 *info = &source->info;
    char error[256] = {0};

    assert(have_mmap_lock());
    if (!source->image_view && source->file_offset &&
        getenv("LATX_AOT_V2_REQUIRE_FULL_PE_MAPPING")) {
        return reject_pe_registration(source, "partial-mapping");
    }
    if (!thread_cpu ||
        !info->exec_range_count ||
        info->exec_range_count > LAT_AOT_V2_MAX_EXEC_RANGES ||
        !pe_page_is_readonly_code(info->exec_ranges[0].begin)) {
        return reject_pe_registration(source, "cpu-or-exec-range");
    }
    LatAotGuestRangeV2 ranges[LAT_AOT_V2_MAX_EXEC_RANGES];
    size_t range_count = 0;
    const char *range_reason = NULL;
    LatAotV2PeModulePreparation preparation = {0};
    pthread_t worker;
    bool pipelined = pipeline && pipeline->started && !ensure_registry() &&
        !memcmp(info->source_sha256, pipeline->digest, sizeof(pipeline->digest));
    bool parallel = pipelined ||
        start_pe_module_preparation(source, &preparation, &worker);
    bool ranges_valid = false;
    int loaded;
    if (parallel) {
        if (pipelined) {
            pipeline->allow_open = true;
            qemu_sem_post(&pipeline->gate);
        }
        /* The worker owns only the module fd. The caller retains both locks
         * and verifies the actual guest mappings before publishing an instance.
         */
        ranges_valid = collect_live_pe_exec_ranges_locked(
            source, ranges, G_N_ELEMENTS(ranges), &range_count, &range_reason);
        if (pipelined) {
            join_pe_pipeline(pipeline);
            preparation.result = pipeline->result;
            preparation.module = pipeline->module;
            preparation.trusted_identity = pipeline->trusted_identity;
            preparation.error_number = pipeline->error_number;
            memcpy(preparation.error, pipeline->error, sizeof(preparation.error));
        } else if (pthread_join(worker, NULL)) {
            abort();
        }
        loaded = preparation.result;
        if (loaded > 0) {
            loaded = publish_single_module(preparation.module,
                preparation.trusted_identity, false, true, error, sizeof(error));
            if (pipelined && loaded > 0 && getenv("LATX_AOT_V2_REPORT")) {
                fprintf(stderr, "latx: AOT v2 PE module prepared early pid=%d\n",
                        getpid());
            }
        } else if (pipelined) {
            loaded = load_cached_modules(info->source_sha256, false, true,
                                         error, sizeof(error));
        } else {
            memcpy(error, preparation.error, sizeof(error));
            errno = preparation.error_number;
        }
    } else {
        loaded = load_cached_modules(info->source_sha256, false, true,
                                     error, sizeof(error));
    }
    if (loaded <= 0) {
        if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
            char digest[65];
            digest_hex(info->source_sha256, digest);
            fprintf(stderr,
                    "latx: AOT v2 PE registration rejected pid=%d source=%s "
                    "reason=load-cache loaded=%d error=%s errno=%d\n",
                    getpid(), digest, loaded, error, errno);
        }
        if (loaded < 0 && getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr, "latx: AOT v2 PE module rejected: %s\n", error);
        }
        return loaded;
    }
    LatAotV2RuntimeModule *module = find_runtime_module(info->source_sha256);
    if (!module) {
        return reject_pe_registration(source, "module-not-loaded");
    }
    uint64_t module_flags = module->loaded.descriptor->module_flags;
    bool pe32 = info->machine == LAT_PE_MACHINE_I386;
    if (pe32 != !!(module_flags & LAT_AOT_MODULE_PE32)) {
        return reject_pe_registration(source, "source-mode-mismatch");
    }
    bool rebase_safe = pe32 ? module->loaded.pe32_rebase_tbs ||
        (module_flags & LAT_AOT_MODULE_PE32_REBASE_SAFE) :
        (module_flags & LAT_AOT_MODULE_RELOCATABLE_GUEST);
    if (!rebase_safe && info->guest_base != info->preferred_base) {
        return reject_pe_registration(source, "fixed-base-mismatch");
    }
    if (pe_source_has_active_instance_locked(source)) {
        return reject_pe_registration(source, "already-registered");
    }
    if (!pe_module_config_matches(module, thread_cpu, cflags,
                                  info->preferred_base)) {
        if (getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr,
                    "latx: AOT v2 PE configuration mismatch; using JIT\n");
        }
        return reject_pe_registration(source, "configuration-mismatch");
    }

    /* Wine maps executable PE sections separately. Bind the complete live
     * instance only after every mapping contributing code has been validated.
     */
    if (!parallel) {
        ranges_valid = collect_live_pe_exec_ranges_locked(
            source, ranges, G_N_ELEMENTS(ranges), &range_count, &range_reason);
    }
    if (!ranges_valid) {
        return reject_pe_registration(
            source, range_reason ? range_reason : "live-ranges");
    }
    if (parallel && !pe_mapping_files_unchanged_locked(source)) {
        return reject_pe_registration(source, "mapped-file-changed-during-module-load");
    }
    struct stat module_status;
    bool use_verified_bounds = module->pe_bounds_identity_valid &&
        !fstat(module->loaded.backing_fd, &module_status) &&
        lat_guest_pe_same_file_v2(&module->pe_bounds_identity, &module_status);
    LatAotModuleGuestCoverageV2 coverage = lat_aot_v2_module_check_guest_ranges(
        &module->loaded, info->guest_base, ranges, range_count,
        use_verified_bounds);
    if (coverage == LAT_AOT_TB_OUTSIDE_GUEST_RANGES) {
        return reject_pe_registration(source, "tb-outside-source");
    }
    if (coverage == LAT_AOT_PC_MAP_OUTSIDE_GUEST_RANGES) {
        return reject_pe_registration(source, "pc-map-outside-source");
    }
    LatAotV2RuntimeInstance *instance = NULL;
    int result = register_module_instance(
        module, info->guest_base, ranges[0].begin,
        ranges[range_count - 1].end, ranges, range_count, &instance);
    if (result) {
        if (getenv("LATX_AOT_V2_TRACE_PE_REGISTER")) {
            char digest[65];
            digest_hex(info->source_sha256, digest);
            fprintf(stderr,
                    "latx: AOT v2 PE registration rejected pid=%d source=%s "
                    "reason=register-instance errno=%d\n",
                    getpid(), digest, errno);
        }
        if (getenv("LATX_AOT_V2_REPORT")) {
            fprintf(stderr, "latx: AOT v2 PE registration rejected: %s\n",
                    strerror(errno));
        }
        return -1;
    }
    LatAotV2ModuleStats *stats = add_pe_module_stats(source);
    instance->stats = stats;
    if (stats) {
        atomic_store_explicit(&stats->state, LAT_AOT_V2_MODULE_REGISTERED,
                              memory_order_release);
        atomic_fetch_add_explicit(&stats->live_instances, 1,
                                  memory_order_release);
    }
    if (getenv("LATX_AOT_V2_REPORT")) {
        char digest[65];
        digest_hex(info->source_sha256, digest);
        fprintf(stderr,
                "latx: AOT v2 PE registered pid=%d base=0x%llx source=%s "
                "module=%s\n", getpid(),
                (unsigned long long)info->guest_base, digest, module->path);
    }
    return 1;
}

static int register_pe_source_locked(LatAotV2PeSourceMapping *source,
                                     uint32_t cflags)
{
    return register_pe_source_with_pipeline(source, cflags, NULL);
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
    for (LatAotV2PeSourceMapping *source = pe_source_mappings; source;
         source = source->next) {
        if (guest_start < source->guest_start + source->mapping_size &&
            guest_end > source->guest_start &&
            register_pe_source_locked(
                source, thread_cpu ? thread_cpu->tcg_cflags : 0) > 0) {
            atomic_fetch_add(&revalidated_instances, 1);
            registered = true;
        }
    }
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
            instance->stats = stats;
            if (stats) {
                atomic_store_explicit(&stats->registration_ns,
                                      registration_ns,
                                      memory_order_release);
                atomic_fetch_add_explicit(&stats->live_instances, 1,
                                          memory_order_release);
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
    int bundled = latc_bundle_verified_guest(expected->source_sha256,
                                              guest_base, guest_end);
    *exec_range_count = 0;
    if (bundled < 0) {
        snprintf(error, error_size, "cannot read verified bundle identity");
        return -1;
    }
    if (bundled) {
        digest_bytes(LATC_BUILD_ID, strlen(LATC_BUILD_ID),
                     expected->codegen_id);
        expected->available_features = available_aot_features();
    }
    gchar *file = NULL;
    gsize size = 0;
    if (latc_bundle_sealed_guest_fd(NULL) >= 0) {
        snprintf(error, error_size, "runtime source inspection is unavailable in sealed Stage1");
        return -1;
    }
    if (!g_file_get_contents(path, &file, &size, NULL) ||
        size < sizeof(Elf64_Ehdr)) {
        if (bundled) {
            exec_ranges[0] = (LatAotGuestRangeV2) {
                .begin = *guest_base,
                .end = *guest_end,
            };
            *exec_range_count = 1;
            g_free(file);
            return 0;
        }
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
    if (!bundled) {
        lat_file_digest_bytes(file, size, expected->source_sha256);
        digest_bytes(LATC_BUILD_ID, strlen(LATC_BUILD_ID),
                     expected->codegen_id);
        expected->available_features = available_aot_features();
    }
    *guest_base = begin;
    *guest_end = end;
    g_free(file);
    return 0;
}

static int prepare_key_journal_config(CPUArchState *env, char *error, size_t size)
{
    LatTranslationConfig config;
    latx_translation_config_capture(env, env_cpu(env)->tcg_cflags, &config);
    GBytes *bytes;
    if (lat_translation_config_encode(&config, &bytes, error, size)) return -1;
    if (lat_translation_config_digest(&config, key_journal_config_digest, error, size)) {
        g_bytes_unref(bytes);
        return -1;
    }
    int fd = sealed_config_fd("latc-journal-config", bytes, error, size);
    g_bytes_unref(bytes);
    if (fd < 0) return -1;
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
    uint64_t span = stats->pe32_image_size;
    for (unsigned i = 0; !stats->pe32 && i < stats->key_exec_range_count; i++) {
        span = MAX(span, stats->key_exec_ranges[i].end);
    }
    char source_path[PATH_MAX];
    const char *host_path = NULL;
    if (deferred_keys && !stats->pe_image) {
        char proc_fd[64];
        snprintf(proc_fd, sizeof(proc_fd), "/proc/thread-self/fd/%d", stats->source_fd);
        ssize_t length = readlink(proc_fd, source_path, sizeof(source_path));
        if (length <= 0 || length >= sizeof(source_path) || source_path[0] != '/') {
            g_strlcpy(attach->error, "cannot resolve original ELF path", sizeof(attach->error));
            return NULL;
        }
        source_path[length] = 0;
        host_path = source_path;
    }
    int config = sealed_config_fd("latc-bitmap-config", single_cold_config,
                                  attach->error, sizeof(attach->error));
    if (config < 0) return NULL;
    LatKeyJournalIdentity identity;
    char epoch[33];
    int fd = -1;
    int result = latcd_journal_register_bitmap_source(lat_aot_cache_path(),
        stats->source_fd, host_path, stats->source_sha256, build, codegen, config, span,
        LATCD_JOURNAL_DEFAULT_BYTES, stats->pe32, &identity, epoch, &fd,
        attach->error, sizeof(attach->error));
    close(config);
    if (result) return NULL;
    LatKeyBitmap *bitmap = g_new0(LatKeyBitmap, 1);
    if (memcmp(identity.config_sha256, single_config_digest, 32) ||
        !latc_aot_v2_record_journal_epoch(epoch, host_path != NULL)) {
        g_strlcpy(attach->error, "cannot bind or protect journal bitmap", sizeof(attach->error));
    } else if (!lat_key_bitmap_map(fd, span, &identity, bitmap,
                                   attach->error, sizeof(attach->error))) {
        uint32_t flags = LAT_AOT_TB_PARALLEL | (stats->pe32 ? 0 : LAT_AOT_TB_CODE64);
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
            build, codegen, single_config_digest, bitmap, source, &packed, error, 256);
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
        sync_lookup_pe_manifest(key_retry.pc);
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
    if (option_masked_memory) {
        return 0;
    }
    const char *cache = lat_aot_cache_path();
    if (cache && !lat_aot_read_only() && !lat_aot_single_generation_cold()) {
        bool configured = lat_aot_deferred_cache();
        if (configured != deferred_keys) {
            fprintf(stderr, "latx: deferred key mode and cache must match\n");
            _exit(125);
        }
        if (deferred_keys) {
            LatTranslationConfig config;
            uint8_t digest[32];
            g_autoptr(GBytes) encoded = NULL;
            if (key_journal_enabled || (lat_aot_module_path() && *lat_aot_module_path()) ||
                aot_v2_strict || aot_v2_reject_miss || getenv("LATC_STRICT_FILE_AOT") ||
                !latx_single_generation_config(env, env_cpu(env)->tcg_cflags, false, &config) ||
                lat_translation_config_digest(&config, digest, NULL, 0) ||
                lat_translation_config_encode(&config, &encoded, NULL, 0) ||
                !lease_deferred_cache(cache, encoded)) {
                fprintf(stderr, "latx: incompatible deferred key configuration\n");
                _exit(125);
            }
            latc_aot_v2_set_single_config(digest, encoded);
        }
    } else if (deferred_keys) {
        fprintf(stderr, "latx: deferred key collection requires a multi-generation cache\n");
        _exit(125);
    }
    if (cold_path_marks) {
        session_initialize();
        latc_aot_v2_drain_mmaps();
        return 0;
    }
    if (key_bitmap_enabled) {
        if (getenv("LATX_AOT_V2_PRECOMPILE") || getenv("LATC_STRICT_AOT_COLLECT") ||
            getenv("LATX_AOT_V2_COLLECT_PE_ONLY") || getenv("LATX_AOT_V2_COLLECT_ONLY")) {
            fprintf(stderr, "latx: local journal cannot be combined with precompile or collection overrides\n");
            _exit(125);
        }
        if (!single_cold_config || !cache || !*cache ||
            (mkdir(cache, 0700) && errno != EEXIST) || latcd_journal_prepare_root(cache)) {
            fprintf(stderr, "latx: local journal requires a private cold cache and effective configuration\n");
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
    if (!deferred_keys && latc_aot_v2_mapping_enabled() && lat_aot_socket_path() &&
        !pe_submission_config) {
        LatTranslationConfig config;
        latx_translation_config_capture(env, env_cpu(env)->tcg_cflags, &config);
        char error[256];
        if (lat_translation_config_encode(&config, &pe_submission_config,
                                           error, sizeof(error))) {
            fprintf(stderr, "latx: cannot encode PE submission configuration: %s\n", error);
        }
    }
    if (key_journal_enabled && key_journal_config_fd < 0) {
        char error[256] = "missing daemon socket";
        if (!lat_aot_socket_path() || prepare_key_journal_config(env, error, sizeof(error))) {
            fprintf(stderr, "latx: cannot prepare key journal: %s\n", error);
            _exit(125);
        }
    }
    const char *module_path = lat_aot_module_path();
    const char *source_path = getenv("LATX_AOT_V2_SOURCE");
    bool strict = aot_v2_strict;
    signal_invalidation_test =
        getenv("LATX_AOT_V2_TEST_SIGNAL_INVALIDATION_RACE") != NULL;
    if (latc_aot_v2_mapping_enabled() &&
        (ensure_registry() || ensure_signal_invalidation_test_worker())) {
        fprintf(stderr, "latx: cannot initialize AOT v2 registry: %s\n",
                strerror(errno));
        return strict ? -1 : 0;
    }
    if (lat_aot_read_only() || lat_aot_single_generation_cold()) prepared = true;
    session_initialize();
    drain_mappings();
    if (getenv("LATX_AOT_V2_PE_MANIFEST_SEED")) {
        bool mmap_held = have_mmap_lock();
        if (!mmap_held) mmap_lock();
        sync_pe_manifest(0, false);
        if (!mmap_held) mmap_unlock();
    }
    if (deferred_keys && registry_initialized && !latx_wine &&
        !cached_pe_manifest && !auto_pe_manifest_path && !cached_disable_exec &&
        !cached_trace_lookup && !cached_trace_wine_dispatcher &&
        !cached_trace_dispatch_misses && !dispatch_miss_tracking_enabled()) {
        /* Never override a module registration or PE mapping seen at startup. */
        LatcAotV2DispatchState expected = LATC_AOT_V2_DISPATCH_UNDECIDED;
        atomic_compare_exchange_strong_explicit(&latc_aot_v2_dispatch_state, &expected,
            LATC_AOT_V2_DISPATCH_EMPTY_ELF, memory_order_release, memory_order_relaxed);
    }
    if (prepared || !module_path || !*module_path) {
        return 0;
    }
    prepared = true;
    char error[256] = {0};
    LatAotExpectedV2 expected = {0};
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

static bool pread_exact(int fd, void *buffer, size_t size, uint64_t offset)
{
    uint8_t *cursor = buffer;
    while (size) {
        ssize_t bytes = pread(fd, cursor, size, offset);
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes <= 0) return false;
        cursor += bytes;
        offset += bytes;
        size -= bytes;
    }
    return true;
}

static bool elf_symbol_value(int fd, const char *wanted, uint64_t *value)
{
    struct stat status;
    Elf64_Ehdr header;
    if (fstat(fd, &status) || status.st_size < (off_t)sizeof(header) ||
        !pread_exact(fd, &header, sizeof(header), 0) ||
        memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_shentsize != sizeof(Elf64_Shdr) ||
        !header.e_shnum || header.e_shoff > (uint64_t)status.st_size) {
        return false;
    }
    uint64_t table_size = (uint64_t)header.e_shnum * sizeof(Elf64_Shdr);
    if (table_size > (64u << 20) ||
        table_size > (uint64_t)status.st_size - header.e_shoff) {
        return false;
    }
    Elf64_Shdr *sections = g_try_malloc(table_size);
    if (!sections ||
        !pread_exact(fd, sections, table_size, header.e_shoff)) {
        g_free(sections);
        return false;
    }
    bool found = false;
    for (uint16_t i = 0; i < header.e_shnum && !found; i++) {
        const Elf64_Shdr *symbols = &sections[i];
        if (symbols->sh_type != SHT_SYMTAB ||
            symbols->sh_entsize != sizeof(Elf64_Sym) ||
            symbols->sh_size % sizeof(Elf64_Sym) ||
            symbols->sh_size > (64u << 20) ||
            symbols->sh_link >= header.e_shnum ||
            symbols->sh_offset > (uint64_t)status.st_size ||
            symbols->sh_size > (uint64_t)status.st_size - symbols->sh_offset) {
            continue;
        }
        const Elf64_Shdr *strings = &sections[symbols->sh_link];
        if (strings->sh_type != SHT_STRTAB ||
            strings->sh_size > (64u << 20) ||
            strings->sh_offset > (uint64_t)status.st_size ||
            strings->sh_size > (uint64_t)status.st_size - strings->sh_offset) {
            continue;
        }
        size_t symbol_count = symbols->sh_size / sizeof(Elf64_Sym);
        Elf64_Sym *entries = g_try_malloc(symbols->sh_size);
        char *names = g_try_malloc(strings->sh_size);
        if (entries && names &&
            pread_exact(fd, entries, symbols->sh_size, symbols->sh_offset) &&
            pread_exact(fd, names, strings->sh_size, strings->sh_offset)) {
            for (size_t j = 0; j < symbol_count; j++) {
                if (!entries[j].st_name || entries[j].st_name >= strings->sh_size ||
                    !memchr(names + entries[j].st_name, 0,
                            strings->sh_size - entries[j].st_name)) {
                    continue;
                }
                if (!strcmp(names + entries[j].st_name, wanted)) {
                    *value = entries[j].st_value;
                    found = true;
                    break;
                }
            }
        }
        g_free(names);
        g_free(entries);
    }
    g_free(sections);
    return found;
}

static uint64_t wine_dispatcher_elf_target(void)
{
    for (LatAotV2ModuleStats *stats = atomic_load_explicit(
             &module_stats, memory_order_acquire); stats;
         stats = stats->next) {
        uint64_t base = atomic_load_explicit(&stats->source_base,
                                             memory_order_acquire);
        uint64_t symbol;
        if (stats->source_fd < 0 || !base ||
            !elf_symbol_value(stats->source_fd,
                              "__wine_syscall_dispatcher", &symbol) ||
            symbol > UINT64_MAX - base) {
            continue;
        }
        uint64_t target = base + symbol;
        uint64_t rva = target - base;
        for (uint16_t i = 0; i < stats->key_exec_range_count; i++) {
            if (rva >= stats->key_exec_ranges[i].begin &&
                rva < stats->key_exec_ranges[i].end) {
                return target;
            }
        }
    }
    return 0;
}

bool latc_aot_v2_note_cached_miss(const LatcAotV2Target *target)
{
    if (!target || !target->context || target->host_address) {
        return false;
    }
    if (pe_source_for_pc(target->guest_pc, NULL) &&
        read_pe_runtime_jump_pattern(target->guest_pc, NULL)) {
        return true;
    }
    LatAotV2ModuleStats *stats =
        target->context == (const void *)&tracked_nonfile_miss ? NULL :
        (LatAotV2ModuleStats *)target->context;
    note_dispatch_miss(stats, target->guest_pc, target->cflags);
    return false;
}

bool latc_aot_v2_find_target(CPUState *cpu, target_ulong guest_pc,
                             uint32_t cflags, LatcAotV2Target *result)
{
    if (cold_path_marks) {
        return false;
    }
    if (cached_disable_exec ||
        (!read_only_mapping_enabled && !latc_aot_v2_mapping_enabled())) {
        return false;
    }
    latc_aot_v2_drop_idle_reader();
    sync_lookup_pe_manifest(guest_pc);
    CPUX86State *env = cpu ? cpu->env_ptr : NULL;
    bool code64 = env && (env->hflags & HF_CS64_MASK);
    if (!code64) {
        promote_pe32_header(guest_pc);
    }
    uint32_t tb_flags = LAT_AOT_TB_PARALLEL | (code64 ? LAT_AOT_TB_CODE64 : 0);
    uint64_t runtime_jump_target;
    LatGuestPeSourceV2 pe;
    if (code64 && pe_source_for_pc(guest_pc, &pe) &&
        pe.machine == LAT_PE_MACHINE_AMD64 &&
        read_pe_runtime_jump(guest_pc, &runtime_jump_target)) {
        CPUX86State *env = cpu->env_ptr;
        env->regs[R_EAX] = runtime_jump_target;
        atomic_fetch_add_explicit(&pe_patch_dispatches, 1,
                                  memory_order_relaxed);
        if (cached_trace_lookup) {
            fprintf(stderr,
                    "latx: AOT v2 PE runtime jump pid=%d from=0x%llx "
                    "to=0x%llx\n", getpid(),
                    (unsigned long long)guest_pc,
                    (unsigned long long)runtime_jump_target);
        }
        guest_pc = runtime_jump_target;
    }
    if (code64 && latx_wine && guest_pc == LATX_WINE_DISPATCHER_PTR_ADDR) {
        uint64_t cached = atomic_load_explicit(&wine_dispatcher_cached_target,
                                               memory_order_acquire);
        size_t generation = atomic_load_explicit(&module_stats_count,
                                                 memory_order_acquire);
        if (!cached && atomic_load_explicit(&wine_dispatcher_probe_generation,
                                            memory_order_acquire) != generation) {
            uint64_t observed;
            if (read_mapped_guest_bytes(0x7ffe1000, &observed,
                                        sizeof(observed)) && observed) {
                uint64_t expected = 0;
                atomic_compare_exchange_strong_explicit(
                    &wine_dispatcher_cached_target, &expected, observed,
                    memory_order_release, memory_order_relaxed);
            }
            cached = atomic_load_explicit(&wine_dispatcher_cached_target,
                                          memory_order_acquire);
            if (!cached) {
                uint64_t target = wine_dispatcher_elf_target();
                uint64_t expected = 0;
                if (target) {
                    atomic_compare_exchange_strong_explicit(
                        &wine_dispatcher_cached_target, &expected, target,
                        memory_order_release, memory_order_relaxed);
                }
                cached = atomic_load_explicit(&wine_dispatcher_cached_target,
                                              memory_order_acquire);
            }
            if (!cached) {
                atomic_store_explicit(&wine_dispatcher_probe_generation,
                                      generation, memory_order_release);
            }
        }
        guest_pc = cached;
        const char *trace_dispatcher = cached_trace_wine_dispatcher;
        if (trace_dispatcher && *trace_dispatcher) {
            fprintf(stderr,
                    "latx: resolving Wine dispatcher target pid=%d target=0x%llx\n",
                    getpid(), (unsigned long long)cached);
        }
    }
    const char *trace_dispatcher = cached_trace_wine_dispatcher;
    if (trace_dispatcher && *trace_dispatcher) {
        static _Thread_local uint64_t last_value = UINT64_MAX;
        uint64_t translated = 0, direct = 0;
        bool translated_ok = read_mapped_guest_bytes(
            0x7ffe1000, &translated, sizeof(translated));
        struct iovec local = { .iov_base = &direct, .iov_len = sizeof(direct) };
        struct iovec remote = {
            .iov_base = (void *)(uintptr_t)0x7ffe1000,
            .iov_len = sizeof(direct),
        };
        bool direct_ok = process_vm_readv(
            getpid(), &local, 1, &remote, 1, 0) == sizeof(direct);
        uint64_t observed = translated_ok ? translated : 0;
        if (observed != last_value) {
            fprintf(stderr,
                    "latx: wine dispatcher trace pid=%d pc=0x%llx guest=0x7ffe1000 "
                    "host=0x%llx translated_ok=%d translated=0x%llx "
                    "direct_ok=%d direct=0x%llx\n",
                    getpid(), (unsigned long long)guest_pc,
                    (unsigned long long)(uintptr_t)g2h_untagged(0x7ffe1000),
                    translated_ok, (unsigned long long)translated,
                    direct_ok, (unsigned long long)direct);
            last_value = observed;
        }
    }
    const char *disabled_source = cached_disabled_exec_source;
    if (disabled_source && *disabled_source) {
        LatGuestPeSourceV2 source;
        char digest[65];
        if (pe_source_for_pc(guest_pc, &source)) {
            digest_hex(source.sha256, digest);
            if (!strcmp(digest, disabled_source)) {
                return false;
            }
        }
    }
    if (!registry_initialized || !result) {
        trace_lookup_reject("registry-unavailable", guest_pc, cflags, NULL, NULL);
        if (aot_v2_reject_miss) {
            fprintf(stderr,
                    "latc: strict AOT rejected runtime TB generation at "
                    "0x%llx cflags=0x%x file=%d program=0\n",
                    (unsigned long long)guest_pc, cflags,
                    latc_aot_v2_is_file_pc(guest_pc));
            _exit(125);
        }
        return false;
    }
    if (aot_v2_collect_only) {
        if (aot_v2_reject_miss) {
            trace_lookup_reject("collect-only", guest_pc, cflags, NULL, NULL);
            fprintf(stderr,
                    "latc: strict AOT rejected runtime TB generation at "
                    "0x%llx cflags=0x%x file=%d program=0\n",
                    (unsigned long long)guest_pc, cflags,
                    latc_aot_v2_is_file_pc(guest_pc));
            _exit(125);
        }
        if (getenv("LATX_AOT_V2_TRACE_MISSES") &&
            atomic_fetch_add(&traced_dispatch_misses, 1) < 32) {
            fprintf(stderr,
                    "latx: collect-only miss pid=%d pc=0x%llx pe_source=%d "
                    "flags=0x%x\n", getpid(), (unsigned long long)guest_pc,
                    pe_source_for_pc(guest_pc, NULL),
                    aot_v2_semantic_flags(cflags));
        }
        note_dispatch_miss(NULL, guest_pc, cflags);
        latc_aot_v2_note_jit_key(guest_pc, cflags);
        return false;
    }
    uint64_t inactive_generation = atomic_load_explicit(
        &registry_generation, memory_order_acquire);
    if (!atomic_load_explicit(&active, memory_order_acquire)) {
        bool track = cached_trace_dispatch_misses || dispatch_miss_tracking_enabled();
        LatAotV2ModuleStats *stats = track ? module_stats_for_pc(guest_pc) :
                                           NULL;
        set_registry_miss_target(result, guest_pc, cflags,
                                 inactive_generation, stats, track);
        if (track) {
            note_dispatch_miss(stats, guest_pc, cflags);
        }
        trace_lookup_reject("registry-inactive", guest_pc, cflags, stats, NULL);
        if (aot_v2_reject_miss) {
            fprintf(stderr,
                    "latc: strict AOT rejected runtime TB generation at "
                    "0x%llx cflags=0x%x file=%d program=0\n",
                    (unsigned long long)guest_pc, cflags,
                    latc_aot_v2_is_file_pc(guest_pc));
            _exit(125);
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
                fprintf(stderr,
                        "latc: strict AOT rejected runtime TB generation at "
                        "0x%llx cflags=0x%x file=%d program=0\n",
                        (unsigned long long)guest_pc, cflags,
                        latc_aot_v2_is_file_pc(guest_pc));
                _exit(125);
            }
            latc_aot_v2_note_jit_key(guest_pc, cflags);
            return false;
        }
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
        bool pe_retry_done = false;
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
            if (!pe_retry_done && pe_source_for_pc(guest_pc, NULL)) {
                pe_retry_done = true;
                if (retry_register_pe_source_for_pc(guest_pc, cflags) > 0) {
                    continue;
                }
            }
            bool track = cached_trace_dispatch_misses || dispatch_miss_tracking_enabled();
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
                fprintf(stderr,
                        "latc: strict AOT rejected runtime TB generation at "
                        "0x%llx cflags=0x%x file=%d program=0\n",
                        (unsigned long long)guest_pc, cflags,
                        latc_aot_v2_is_file_pc(guest_pc));
                _exit(125);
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
    if (runtime_instance->stats) {
        stats = runtime_instance->stats;
    }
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
        if (target_held) {
            atomic_fetch_sub_explicit(&instance->readers, 1,
                                      memory_order_seq_cst);
            result->reader_held = false;
        }
        trace_lookup_reject("activation-failed", guest_pc, cflags, stats, &target);
        note_dispatch_miss(stats, guest_pc, cflags);
        if (aot_v2_reject_miss) {
            fprintf(stderr,
                    "latc: strict AOT rejected runtime TB generation at "
                    "0x%llx cflags=0x%x file=%d program=0\n",
                    (unsigned long long)guest_pc, cflags,
                    latc_aot_v2_is_file_pc(guest_pc));
            _exit(125);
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
    if (code64 && legacy_fast_cache) {
        uint32_t jump_hash = tb_jmp_cache_hash_func(guest_pc);
        CPUArchState *env = (CPUArchState *)cpu->env_ptr;
        FastTB *jump_cache = env->tb_jmp_cache_ptr;
        LatxAotV2FastTB *aot_cache = env->aot_v2_jmp_cache_ptr;
        qatomic_set(&aot_cache[jump_hash].ordinary_coverage_counter,
                    coverage_probe.slot ? &coverage_probe.slot->legacy_hits : NULL);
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

static __attribute__((noinline)) void trace_pe_entry(
    CPUArchState *env, const LatcAotV2Target *target,
    const LatAotV2RuntimeModule *module, uint64_t bias)
{
    const char *trace_source = cached_trace_lookup_source;
    if (trace_source && *trace_source) {
        char source[65];
        digest_hex(module->loaded.note.source_sha256, source);
        static _Atomic uint64_t traced_source_hits;
        if (!strcmp(trace_source, source) &&
            atomic_fetch_add(&traced_source_hits, 1) < 100000) {
            fprintf(stderr,
                    "latx: AOT v2 PE source hit pid=%d pc=0x%llx "
                    "rva=0x%llx cflags=0x%x\n", getpid(),
                    (unsigned long long)target->guest_pc,
                    (unsigned long long)(target->guest_pc - bias),
                    target->cflags);
        }
    }
    if (trace_jit_key(target->guest_pc)) {
        fprintf(stderr,
                "latx: AOT v2 PE execution entered pid=%d pc=0x%llx "
                "rsp=0x%llx host=%p\n", getpid(),
                (unsigned long long)target->guest_pc,
                (unsigned long long)env->regs[R_ESP], target->host_address);
        trace_guest_registers("entry", env, target->guest_pc);
    }
    if (cached_trace_lookup) {
        uint64_t limit = lookup_trace_limit();
        if (!limit || atomic_fetch_add(&traced_pe_hits, 1) < limit) {
            char source[65];
            digest_hex(module->loaded.note.source_sha256, source);
            fprintf(stderr,
                    "latx: AOT v2 PE lookup trace stage=hit pid=%d "
                    "pc=0x%llx base=0x%llx source=%s rva=0x%llx "
                    "cflags=0x%x registry_state=found\n", getpid(),
                    (unsigned long long)target->guest_pc,
                    (unsigned long long)bias, source,
                    (unsigned long long)(target->guest_pc - bias),
                    target->cflags);
        }
    }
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
    bool is_pe = module && module->pe_config;
    bool pe32 = module && (module->loaded.descriptor->module_flags & LAT_AOT_MODULE_PE32);
    if (pe32) {
        if (!is_pe || !pe32_compat_mode(env)) {
            goto reject;
        }
    } else if (!(env->hflags & HF_CS64_MASK)) {
        goto reject;
    }
    if (is_pe && !pe_module_live_config_matches(module, cpu, target->cflags)) {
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
    if (is_pe) {
        if (unlikely(count_dispatch_lookups) && runtime->stats &&
            target->guest_pc >= instance->guest_load_bias) {
            atomic_store_explicit(&runtime->stats->last_aot_rva,
                                  target->guest_pc - instance->guest_load_bias,
                                  memory_order_relaxed);
        }
        if (unlikely(cached_trace_pe_entry)) {
            trace_pe_entry(env, target, module, instance->guest_load_bias);
        }
    }
#ifdef CONFIG_LATX_FAST_JMPCACHE
    qatomic_set(&env->aot_v2_current_context, instance);
    if (!is_pe && lat_aot_cache_path()) {
        uint32_t hash = tb_jmp_cache_hash_func(target->guest_pc);
        latx_aot_v2_fast_jmp_cache_add(
            cpu, hash, target->guest_pc, target->host_address,
            target->context, (const uint64_t *)target->generation_address,
            target->generation, target->guest_slots_end,
            target->guest_slot_count);
    }
#endif
    if (unlikely(count_dispatch_lookups)) {
        LatAotV2DispatchKind kind = is_pe ? LAT_AOT_V2_DISPATCH_PE :
                                          LAT_AOT_V2_DISPATCH_ELF;
        _Atomic uint64_t *lookups = runtime->stats ? runtime->stats->aot_lookups :
                                                  unattributed_aot_lookups;
        atomic_fetch_add_explicit(&lookups[kind], 1, memory_order_relaxed);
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
    bool keep_reader = false;
    if (aot_v2_execution_instance() == instance) {
        LatAotV2RuntimeInstance *runtime = (void *)instance;
        bool is_pe = runtime->runtime_module && runtime->runtime_module->pe_config;
        if (unlikely(cached_trace_pe_entry) && is_pe &&
            trace_jit_key(target->guest_pc)) {
            CPUX86State *env = (CPUX86State *)cpu->env_ptr;
            fprintf(stderr, "latx: AOT v2 PE execution returned pid=%d "
                    "pc=0x%llx rsp=0x%llx host=%p\n", getpid(),
                    (unsigned long long)target->guest_pc,
                    (unsigned long long)env->regs[R_ESP],
                    target->host_address);
            trace_guest_registers("return", env, target->guest_pc);
        }
        keep_reader = normal_native_return && reuse_read_only_dispatch_reader;
        if (!keep_reader) {
            aot_v2_reader_instance = NULL;
            atomic_fetch_sub_explicit(&instance->readers, 1,
                                      memory_order_seq_cst);
        }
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
    if (module->module_flags & LAT_AOT_MODULE_SPLIT_PC_MAP) {
        const LatAotPcMapHostV1 *host = (const void *)module->pc_map_begin;
        size_t count = ((uintptr_t)module->pc_map_end -
                        (uintptr_t)module->pc_map_begin) /
                       lat_aot_pc_map_entry_size(module->module_flags);
        size_t left = lat_aot_pc_map_split_upper_bound(host, count, host_offset);
        if (!left) {
            miss_reason = "pc-map-before-first";
            goto miss;
        }
        const uint32_t *rvas = (const void *)(host + count);
        const LatAotPcMapHostV1 *map = &host[left - 1];
        map_guest_rva = rvas[left - 1];
        map_host_end = (uint64_t)map->host_offset_begin + map->host_size;
        map_stack_delta = map->stack_pointer_delta;
        map_flags = LAT_AOT_PC_MAP_DYNAMIC_STATE |
            (map_stack_delta ? LAT_AOT_PC_MAP_STACK_POINTER_DELTA : 0);
    } else if (module->module_flags & LAT_AOT_MODULE_COMPACT_PC_MAP) {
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
    if (stats && stats->pe_image &&
        (!strcmp(stage, "registry-inactive") ||
         !strcmp(stage, "registry-miss"))) {
        latc_aot_v2_trace_generated_file_tb(guest_pc, cflags);
    }
    LatGuestPeSourceV2 pe;
    bool is_pe = pe_source_for_pc(guest_pc, &pe);
    bool is_elf = !is_pe && stats != NULL;
    if ((!is_elf && !is_pe) ||
        (trace_limit &&
         atomic_fetch_add(&traced_lookup_rejects, 1) >= trace_limit)) {
        return;
    }
    if (is_pe) {
        char source[65];
        digest_hex(pe.sha256, source);
        fprintf(stderr,
                "latx: AOT v2 PE lookup trace stage=%s pid=%d pc=0x%llx "
                "base=0x%llx source=%s rva=0x%x cflags=0x%x "
                "registry_state=%s\n",
                stage, getpid(), (unsigned long long)guest_pc,
                (unsigned long long)pe.guest_base, source, pe.rva, cflags,
                registry_lookup_state_name(target ? target->lookup_state :
                                           LAT_AOT_REGISTRY_NO_INSTANCE));
        return;
    }
    LatAotModuleInstanceV2 *target_instance = target ? target->instance : NULL;
    LatAotV2RuntimeInstance *runtime = runtime_instance_for(target_instance);
    if (!stats) stats = runtime ? runtime->stats : module_stats_for_pc(guest_pc);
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
