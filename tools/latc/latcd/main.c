#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "latcd-protocol.h"
#include "lat-aot-v2.h"
#include "lat-translation-config.h"
#include "lat-tb-key-set.h"
#include "lat-single-current.h"
#include "lat-translation-config.h"
#include "latc-build-id.h"
#include "module-inspect.h"
#include "pe-image.h"
#include "precompile.h"
#include "journal-store.h"
#include "config-host.h"

#include <dlfcn.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#ifdef CONFIG_LOONGARCH_NEW_WORLD
#include <zstd.h>
#else
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#endif

static long superseded_grace_seconds(void);
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if GLIB_CHECK_VERSION(2, 64, 0)
#define LATCD_SPAWN_CHECK_EXIT_STATUS g_spawn_check_wait_status
#else
#define LATCD_SPAWN_CHECK_EXIT_STATUS g_spawn_check_exit_status
#endif

#define LATCD_DEFAULT_MAX_INPUT (UINT64_C(1) << 30)
#define LATCD_DEFAULT_MAX_JOBS 64u
#define LATCD_DEFAULT_MAX_QUEUE_BYTES (UINT64_C(4) << 30)
#define LATCD_DEFAULT_MAX_CACHE_BYTES (UINT64_C(16) << 30)
#define LATCD_AUTO_WORKERS_MAX 8u
#define LATCD_MAX_WORKERS 32u
#define LATCD_DEFAULT_MAX_NEGATIVE 128u
#define LATCD_DEFAULT_NEGATIVE_MS 30000u
#define LATCD_DEFAULT_CPU_SECONDS 1200u
#define LATCD_DEFAULT_ADDRESS_SPACE (UINT64_C(1) << 40)
#define LATCD_DEFAULT_FILE_SIZE UINT64_MAX
#define LATCD_EARLY_MODULE_SYNC_MIN (INT64_C(512) << 20)
#define LATCD_DEFAULT_OPEN_FILES 256u
#define LATCD_BATCH_QUIET_US (INT64_C(100) * 1000)
#define LATCD_BATCH_MAX_US (INT64_C(500) * 1000)
#define LATCD_EXCLUSIVE_DEFAULT_BYTES UINT64_MAX
#define LATCD_EXCLUSIVE_WORK_RATIO 4u
#define LATCD_DOMINANT_WORK_RATIO 4u
#define LATCD_COMPETING_THREADS 1u
#define LATCD_STATIC_GROUP_BOOST_THREADS 4u
#define LATCD_COMPETING_NICE 10
#define LATCD_SUPERSEDED_DIRNAME ".superseded"
#define LATCD_CACHE_MULTI_EXACT_RANGES 'R'
#define LATCD_NATIVE_ZSTD_SUFFIX ".native.zst"
#define LATCD_NATIVE_ZSTD_VERSION 3u
#define LATCD_NATIVE_ZSTD_LEVEL 3
#define LATCD_NATIVE_ZSTD_THREADS 4
#define LATCD_NATIVE_ZSTD_MAGIC "LATNZ03"
#define LATCD_MULTI_CURRENT_RAW 6u
#define LATCD_MULTI_CURRENT_ZSTD 7u
#define LATCD_MAX_CHANNELS 128u
#define LATCD_MAX_FLUSHES 128u
#define LATCD_DEFAULT_SESSION_LEASE_MS 15000u
#define LATCD_DEFAULT_SESSION_CLOSE_MS 1000u
#define LATCD_MAX_SESSIONS 4096u
#define LATCD_MAX_SESSION_PARTICIPANTS 4096u
#define LATCD_MAX_DEFERRED_SOURCES 4096u
#define LATCD_OFFLINE_GATE_MS 120000
#define LATCD_OFFLINE_CFG_WRITE_MIN_KEYS (UINT64_C(1) << 20)
#define LATCD_OFFLINE_SHARD_OVERLAP_MIN_KEYS (UINT64_C(1) << 20)
#define LATCD_OFFLINE_ANALYSIS_US (180 * G_USEC_PER_SEC)

static bool single_generation_enabled(void)
{
    const char *value = getenv("LATCD_SINGLE_GENERATION");
    return !value || strcmp(value, "0");
}

typedef struct LatcdConfig {
    const char *socket_path;
    const char *cache_dir;
    const char *compiler;
    const char *runner;
    const char *runtime_dir;
    const char *x86_rootfs;
    const char *stats_path;
    const char *deferred_config;
    bool deferred_auto;
    uint64_t max_input;
    uint64_t address_space_limit;
    uint64_t file_size_limit;
    uint64_t max_queue_bytes;
    uint64_t max_cache_bytes;
    uint32_t max_jobs;
    unsigned offline_lookahead;
    bool max_jobs_explicit;
    uint32_t workers;
    uint32_t max_negative;
    uint32_t negative_ms;
    uint32_t cpu_seconds;
    uint32_t open_files;
    bool flush_only;
    bool live_cache;
    bool exact_pack_ranges;
    bool compress_native;
    uint32_t idle_seconds;
    uint32_t session_lease_ms;
    uint32_t session_close_ms;
    int cache_owner;
} LatcdConfig;

typedef enum LatcdNativeStorage {
    LATCD_NATIVE_STORAGE_RAW,
    LATCD_NATIVE_STORAGE_ZSTD,
} LatcdNativeStorage;

typedef struct LatcdCurrentManifest {
    unsigned version;
    char *module;
    char *native;
    char *tbset;
    char *module_sha256;
    char *native_sha256;
    char *native_file_sha256;
    LatcdNativeStorage native_storage;
    uint64_t native_size;
    uint64_t native_file_size;
    uint64_t published_sequence;
} LatcdCurrentManifest;

typedef struct LatcdNativeIdentity {
    LatcdNativeStorage storage;
    char raw_sha256[65];
    char file_sha256[65];
    uint64_t raw_size;
    uint64_t file_size;
} LatcdNativeIdentity;

typedef struct LatcdNativeZstdHeader {
    uint8_t magic[8];
    uint32_t version;
    uint32_t header_size;
    uint64_t raw_size;
    uint8_t raw_sha256[32];
    uint8_t reserved[8];
} LatcdNativeZstdHeader;

_Static_assert(sizeof(LatcdNativeZstdHeader) == 64,
               "compressed native header size changed");

static void current_manifest_clear(LatcdCurrentManifest *manifest);
static int current_manifest_read(const LatcdConfig *config, const char *hex,
                                 LatcdCurrentManifest *manifest);
static int persisted_manifest_valid(const LatcdConfig *config,
                                    const char source_key[65],
                                    const uint8_t digest[32]);
static int cached_module_inspect(const char *path, const uint8_t digest[32],
                                 LatAotModuleInfoV2 *info);
static void remove_superseded_generation(const LatcdConfig *config,
                                         const char *source_hex,
                                         const char *module_name,
                                         const char *native_name,
                                         const char *tbset_name);
static _Atomic unsigned int active_precompiles;

static uint32_t default_worker_count(void)
{
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 1) {
        return 1;
    }
    return MIN((uint32_t)online, LATCD_AUTO_WORKERS_MAX);
}

typedef struct LatcdEffectiveConfig {
    GBytes *bytes;
    uint8_t digest[32];
} LatcdEffectiveConfig;

typedef struct LatcdColdPath {
    char *path;
    LatcdEffectiveConfig effective;
} LatcdColdPath;

typedef struct LatcdSingleCandidate {
    const LatTbKeySet *requests;
    const LatcdEffectiveConfig *effective;
    int fd;
    struct stat identity;
    bool valid;
    bool sync_attempted;
    int sync_errno;
    uint8_t digest[32];
    char error[256];
} LatcdSingleCandidate;

typedef struct LatcdOfflinePlan {
    char *directory;
    char *snapshot;
    char *output;
    char *raw;
    char *canonical;
    pid_t child;
    int gate;
    int client;
    int64_t expires;
    uint64_t sequence;
    struct stat source_identity;
    struct stat raw_identity;
    uint8_t source[32];
    uint8_t config[32];
    _Atomic bool *reserved;
    struct LatcdService *preparing;
} LatcdOfflinePlan;

typedef struct LatcdSourcePlan {
    const char *directory;
    uint64_t sequence;
} LatcdSourcePlan;

typedef struct LatcdSingleEviction {
    char source[65];
    uint64_t sequence;
} LatcdSingleEviction;

typedef enum LatcdShardSchedule {
    LATCD_SHARDS_DEFAULT,
    LATCD_SHARDS_ORDERED,
    LATCD_SHARDS_OVERLAP,
    LATCD_SHARDS_DEFER_MEMORY,
} LatcdShardSchedule;

typedef struct LatcdJob {
    char *snapshot;
    struct stat source_identity;
    char *tbset;
    bool tbset_canonical;
    bool static_tbset;
    bool single_static_requests;
    bool pe32;
    bool source_only;
    bool static_group_ready;
    bool running;
    bool dirty;
    bool batch;
    bool exclusive;
    bool competing;
    LatcdShardSchedule shard_schedule;
    LatcdEffectiveConfig effective;
    LatcdOfflinePlan *offline_plan;
    GArray *single_evictions;
    char key[130];
    char source_key[65];
    uint8_t digest[32];
    uint32_t priority;
    uint64_t sequence;
    uint64_t accepted_sequence;
    uint64_t compile_sequence;
    uint64_t flush_sequence;
    uint64_t source_size;
    uint64_t work_score;
    uint32_t compiler_threads;
    int64_t batch_started_at_us;
    int64_t ready_at_us;
    int64_t request_arrived_at_us;
    int64_t eligible_at_us;
    int64_t run_started_at_us;
    int64_t publish_started_at_us;
    int64_t publish_finished_at_us;
    int64_t finished_at_us;
    uint64_t pipeline_runs;
    uint64_t initial_runs;
    uint64_t incremental_runs;
    uint64_t zero_delta_runs;
    uint64_t compiler_attempts;
    uint64_t compile_retries;
    uint64_t full_fallbacks;
    uint64_t covered_fallbacks;
    uint64_t dirty_merges;
    uint64_t dirty_requeues;
} LatcdJob;

typedef struct LatcdSourceState {
    uint64_t accepted_sequence;
    uint64_t runtime_accepted_sequence;
    uint64_t published_sequence;
    uint64_t failed_sequence;
    uint64_t single_generation_sequence;
    bool single_generation_frozen;
    bool single_generation_complete;
    bool single_generation_needs_configured_request;
    bool single_generation_config_bound;
    bool single_generation_evicted;
    uint8_t single_generation_config[32];
} LatcdSourceState;

typedef struct LatcdSessionParticipant {
    int64_t last_seen_us;
} LatcdSessionParticipant;

typedef struct LatcdSession {
    GHashTable *participants;
    GHashTable *sources;
    GHashTable *cold_paths;
    int64_t empty_since_us;
    int64_t closed_at_us;
    uint64_t attaches;
    uint64_t heartbeats;
    uint64_t detaches;
    uint64_t leases_expired;
    bool closed;
} LatcdSession;

typedef struct LatcdNegativeEntry {
    uint32_t failures;
    int status;
    int64_t retry_at_us;
} LatcdNegativeEntry;

typedef struct LatcdJournalReceiptState {
    char digest[65];
    uint8_t source_sha256[32];
} LatcdJournalReceiptState;

typedef struct LatcdStaticBarrier {
    char source_key[65];
    uint64_t first_sequence;
    uint64_t last_sequence;
    bool failed;
} LatcdStaticBarrier;

typedef struct LatcdService {
    const LatcdConfig *config;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    GPtrArray *queue;
    GHashTable *active;
    GHashTable *running_sources;
    GHashTable *negative;
    GHashTable *source_states;
    GHashTable *static_barriers;
    GHashTable *journal_receipts;
    GHashTable *sessions;
    GHashTable *deferred;
    GHashTable *cold_paths;
    pthread_t *workers;
    int stopping;
    uint64_t next_sequence;
    uint64_t requests;
    uint64_t queued;
    uint64_t deduplicated;
    uint64_t source_snapshots;
    uint64_t source_reuses;
    uint64_t cold_path_marks;
    uint64_t cold_path_failures;
    uint64_t cache_hits;
    uint64_t compiled;
    uint64_t failed;
    uint64_t negative_hits;
    uint64_t queue_full;
    uint64_t queued_bytes;
    uint64_t session_attaches;
    uint64_t session_heartbeats;
    uint64_t session_detaches;
    uint64_t session_leases_expired;
    uint64_t session_close_events;
    uint64_t sessions_active;
    uint64_t sessions_closed;
    uint64_t deferred_bytes;
    uint64_t single_generation_ignored_requests;
    uint64_t single_generation_ignored_keys;
    bool single_generation;
    _Atomic bool offline_busy;
    uint32_t offline_cfg_threads;
    LatcdOfflinePlan *offline_plan;
    uint32_t exclusive_worker;
} LatcdService;

typedef struct LatcdWorker {
    LatcdService *service;
    uint32_t index;
} LatcdWorker;

typedef struct LatcdFlushTarget {
    char source_key[65];
    uint64_t sequence;
    uint64_t runtime_sequence;
} LatcdFlushTarget;

typedef struct LatcdFlushRequest {
    int client_fd;
    int64_t request_started_at_us;
    GArray *targets;
    LatcdResponseV2 response;
} LatcdFlushRequest;

typedef struct LatcdPrecompileRequest {
    const LatcdConfig *config;
    LatcdService *service;
    int client_fd;
    int source_fd;
    int config_fd;
    uint64_t request_id;
    uint32_t offline_cfg_threads;
} LatcdPrecompileRequest;

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t compiler_process_groups[LATCD_MAX_WORKERS];
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

/* Stack-owned entries exist only while a publisher drops cache_lock. */
typedef struct LatcdPublicationPin {
    const char *cache_dir;
    const char *names[6];
    struct LatcdPublicationPin *next;
} LatcdPublicationPin;
static LatcdPublicationPin *publication_pins;

static bool cache_publication_pinned(const LatcdConfig *config,
                                      const char *name, bool source)
{
    for (LatcdPublicationPin *pin = publication_pins; pin; pin = pin->next) {
        if (strcmp(pin->cache_dir, config->cache_dir)) continue;
        for (unsigned i = 0; i < G_N_ELEMENTS(pin->names); i++) {
            const char *pinned = pin->names[i];
            if (pinned && *pinned && (source ? !strncmp(name, pinned, 64) :
                                             !strcmp(name, pinned))) {
                return true;
            }
        }
    }
    return false;
}

static LatcdSourceState *source_state_locked(LatcdService *service,
                                             const char *source_key);

static int fail(char *error, size_t error_size, const char *format, ...)
{
    if (error && error_size) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(error, error_size, format, arguments);
        va_end(arguments);
    }
    return -1;
}

static bool compile_timing_enabled(void)
{
    return getenv("LATCD_COMPILE_TIMING") != NULL;
}

static int64_t elapsed_ms(int64_t started_at_us)
{
    if (!started_at_us) return 0;
    int64_t elapsed = (g_get_monotonic_time() - started_at_us) / 1000;
    return elapsed < 0 ? 0 : elapsed;
}

static void timing_sync_phase(const char *source, uint64_t sequence,
                              const char *phase, int64_t started_at_us)
{
    if (!compile_timing_enabled()) return;
    fprintf(stderr,
            "latcd: timing sync_phase source=%s sequence=%" PRIu64
            " phase=%s wall_ms=%" PRIi64 "\n",
            source, sequence, phase, elapsed_ms(started_at_us));
}

static void timing_publish_phase(const char *source, uint64_t sequence,
                                 const char *phase, int64_t started_at_us)
{
    if (!compile_timing_enabled()) return;
    fprintf(stderr,
            "latcd: timing publish_phase source=%s sequence=%" PRIu64
            " phase=%s wall_ms=%" PRIi64 "\n",
            source, sequence, phase, elapsed_ms(started_at_us));
}

static int sync_directory(const char *path, char *error, size_t error_size);
static int hex_digest(const char text[64], uint8_t digest[32]);
static bool same_single_current(const LatSingleCurrent *a, const LatSingleCurrent *b);
static char *write_single_temp(const char *dir, const char *name,
                               const void *data, size_t size, bool durable,
                               char *error, size_t error_size);
static bool single_publish_failpoint(const char *name);

static void digest_hex(const uint8_t digest[32], char hex[65])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        hex[i * 2] = digits[digest[i] >> 4];
        hex[i * 2 + 1] = digits[digest[i] & 15];
    }
    hex[64] = '\0';
}

static void expected_codegen_id(uint8_t digest[32])
{
    GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(checksum, (const guchar *)LATC_BUILD_ID,
                      strlen(LATC_BUILD_ID));
    gsize length = 32;
    g_checksum_get_digest(checksum, digest, &length);
    g_checksum_free(checksum);
}

static int read_program_build_id(const char *label, const char *path,
                                 const char *argument,
                                 const char *runtime_dir,
                                 char actual[65], char *error,
                                 size_t error_size)
{
    int output[2];
    if (pipe2(output, O_CLOEXEC | O_NONBLOCK)) {
        return fail(error, error_size, "cannot probe %s %s: %s", label, path,
                    strerror(errno));
    }
    pid_t child = fork();
    if (child == 0) {
        dup2(output[1], STDOUT_FILENO);
        close(output[0]);
        close(output[1]);
        if (runtime_dir) {
            setenv("LD_LIBRARY_PATH", runtime_dir, 1);
        }
        execl(path, path, argument, (char *)NULL);
        _exit(127);
    }
    close(output[1]);
    if (child < 0) {
        close(output[0]);
        return fail(error, error_size, "cannot start %s %s: %s", label, path,
                    strerror(errno));
    }

    char buffer[128] = {0};
    size_t used = 0;
    int status = 0;
    int64_t deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    for (;;) {
        struct pollfd poll_fd = { .fd = output[0], .events = POLLIN | POLLHUP };
        int64_t remaining = deadline - g_get_monotonic_time();
        if (remaining <= 0) {
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            close(output[0]);
            return fail(error, error_size, "%s identity probe timed out: %s",
                        label, path);
        }
        poll(&poll_fd, 1, MIN(50, (int)(remaining / 1000)));
        ssize_t count;
        while (used < sizeof(buffer) - 1 &&
               (count = read(output[0], buffer + used,
                             sizeof(buffer) - 1 - used)) > 0) {
            used += count;
        }
        pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child) {
            while (used < sizeof(buffer) - 1 &&
                   (count = read(output[0], buffer + used,
                                 sizeof(buffer) - 1 - used)) > 0) {
                used += count;
            }
            break;
        }
        if (waited < 0 && errno != EINTR) {
            close(output[0]);
            return fail(error, error_size, "cannot wait for %s identity: %s",
                        label, strerror(errno));
        }
    }
    close(output[0]);
    buffer[used] = '\0';
    g_strchomp(buffer);
    if (!WIFEXITED(status) || WEXITSTATUS(status) || strlen(buffer) != 64) {
        return fail(error, error_size,
                    "%s identity probe failed for %s (status=%d, output=%s)",
                    label, path, WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                    buffer[0] ? buffer : "<empty>");
    }
    memcpy(actual, buffer, 65);
    return 0;
}

static int validate_toolchain(const LatcdConfig *config, char *error,
                              size_t error_size)
{
    char actual[65];
    if (read_program_build_id("latc", config->compiler, "build-id",
                              config->runtime_dir, actual, error, error_size)) {
        return -1;
    }
    if (strcmp(actual, LATC_BUILD_ID)) {
        return fail(error, error_size,
                    "latc build identity mismatch: %s expected=%s actual=%s",
                    config->compiler, LATC_BUILD_ID, actual);
    }
    if (read_program_build_id("runner", config->runner, "--latc-build-id",
                              config->runtime_dir, actual, error, error_size)) {
        return -1;
    }
    if (strcmp(actual, LATC_BUILD_ID)) {
        return fail(error, error_size,
                    "runner build identity mismatch: %s expected=%s actual=%s",
                    config->runner, LATC_BUILD_ID, actual);
    }

    char *runtime_path = g_build_filename(
        config->runtime_dir, LAT_AOT_V2_RUNTIME_SONAME, NULL);
    void *runtime = dlopen(runtime_path, RTLD_NOW | RTLD_LOCAL);
    if (!runtime) {
        fail(error, error_size, "cannot load AOT runtime %s: %s", runtime_path,
             dlerror());
        g_free(runtime_path);
        return -1;
    }
    uint32_t (*abi_version)(void) = dlsym(runtime,
        "lat_aot_runtime_abi_version");
    const char *(*build_id)(void) = dlsym(runtime,
        "lat_aot_runtime_build_id");
    if (!abi_version || !build_id || abi_version() != LAT_AOT_V2_ABI_VERSION) {
        dlclose(runtime);
        int result = fail(error, error_size,
                          "AOT runtime ABI mismatch: %s expected=%u",
                          runtime_path, LAT_AOT_V2_ABI_VERSION);
        g_free(runtime_path);
        return result;
    }
    const char *runtime_id = build_id();
    if (!runtime_id || strcmp(runtime_id, LATC_BUILD_ID)) {
        char mismatch[65] = {0};
        g_strlcpy(mismatch, runtime_id ? runtime_id : "<missing>",
                  sizeof(mismatch));
        dlclose(runtime);
        int result = fail(error, error_size,
                          "AOT runtime build identity mismatch: %s expected=%s actual=%s",
                          runtime_path, LATC_BUILD_ID, mismatch);
        g_free(runtime_path);
        return result;
    }
    dlclose(runtime);
    g_free(runtime_path);
    return 0;
}

static void signal_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static int ensure_private_directory(const char *path, char *error,
                                    size_t error_size)
{
    if (g_mkdir_with_parents(path, 0700)) {
        return fail(error, error_size, "cannot create %s: %s", path,
                    strerror(errno));
    }
    struct stat status;
    if (lstat(path, &status) || !S_ISDIR(status.st_mode) ||
        status.st_uid != geteuid()) {
        return fail(error, error_size, "%s is not a user-owned directory",
                    path);
    }
    if (chmod(path, 0700)) {
        return fail(error, error_size, "cannot protect %s: %s", path,
                    strerror(errno));
    }
    return 0;
}

static int acquire_cache_owner(LatcdConfig *config, bool auto_exact_pack_ranges,
                               char *error, size_t error_size)
{
    if (ensure_private_directory(config->cache_dir, error, error_size)) {
        return -1;
    }
    char *path = g_build_filename(config->cache_dir, LATCD_CACHE_OWNER_LOCK, NULL);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        fail(error, error_size, "cannot open cache owner lock %s: %s", path,
             strerror(errno));
        g_free(path);
        return -1;
    }
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_uid != geteuid() || status.st_nlink != 1 ||
        fchmod(fd, 0600)) {
        fail(error, error_size,
             "cache owner lock is not a private user-owned file: %s", path);
        close(fd);
        g_free(path);
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) {
            fail(error, error_size,
                 "cache is already owned by another latcd: %s",
                 config->cache_dir);
        } else {
            fail(error, error_size, "cannot lock cache %s: %s",
                 config->cache_dir, strerror(errno));
        }
        close(fd);
        g_free(path);
        return -1;
    }
    char existing[2];
    ssize_t n = pread(fd, existing, sizeof(existing), 0);
    bool known = n == sizeof(existing) && existing[1] == '\n' &&
        (existing[0] == LATCD_CACHE_MULTI || existing[0] == LATCD_CACHE_SINGLE_COLD ||
         existing[0] == LATCD_CACHE_SINGLE_WARM || existing[0] == LATCD_CACHE_SINGLE_LIVE ||
         existing[0] == LATCD_CACHE_MULTI_EXACT_RANGES ||
         existing[0] == LATCD_CACHE_DEFERRED);
    /* Keep old multi-generation caches on their original packing policy. */
    if (auto_exact_pack_ranges && (known ? existing[0] == LATCD_CACHE_MULTI : n > 0)) {
        config->exact_pack_ranges = false;
    }
    bool deferred = config->deferred_auto || config->deferred_config;
    char policy = deferred ? LATCD_CACHE_DEFERRED :
                  config->live_cache ? LATCD_CACHE_SINGLE_LIVE :
                  single_generation_enabled() ? LATCD_CACHE_SINGLE_COLD :
                  config->exact_pack_ranges ? LATCD_CACHE_MULTI_EXACT_RANGES : LATCD_CACHE_MULTI;
    bool incompatible = known &&
        (((existing[0] == LATCD_CACHE_MULTI) != (policy == LATCD_CACHE_MULTI)) ||
         (((existing[0] == LATCD_CACHE_MULTI_EXACT_RANGES ||
            existing[0] == LATCD_CACHE_DEFERRED)) != config->exact_pack_ranges) ||
         ((existing[0] == LATCD_CACHE_DEFERRED) != deferred) ||
         (existing[0] == LATCD_CACHE_SINGLE_LIVE && !config->live_cache));
    if (!known) {
        GDir *cache = g_dir_open(config->cache_dir, 0, NULL);
        const char *name;
        incompatible = !cache;
        while (cache && (name = g_dir_read_name(cache))) {
            if (config->exact_pack_ranges && strcmp(name, LATCD_CACHE_OWNER_LOCK)) {
                if (!auto_exact_pack_ranges || deferred) {
                    incompatible = true;
                    break;
                }
                /* A pre-marker cache is not a fresh ranges cache. */
                config->exact_pack_ranges = false;
                policy = LATCD_CACHE_MULTI;
            }
            if (strlen(name) != 72 || !g_str_has_suffix(name, ".current")) continue;
            if (policy != LATCD_CACHE_MULTI) {
                incompatible = true;
            } else {
                g_autofree char *current = g_build_filename(config->cache_dir, name, NULL);
                int manifest = open(current, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
                char prefix;
                if (manifest >= 0) {
                    incompatible = read(manifest, &prefix, 1) == 1 && prefix == '[';
                    close(manifest);
                }
            }
            if (incompatible) break;
        }
        if (cache) g_dir_close(cache);
    }
    if (n < 0 || incompatible) {
        fail(error, error_size, "cannot use cache with a different or unreadable publication mode: %s",
             config->cache_dir);
        close(fd);
        g_free(path);
        return -1;
    }
    if (known && !config->live_cache) policy = existing[0];
    char *owner = g_strdup_printf("%c\npid=%ld\nsocket=%s\nbuild_id=%s\n",
                                  policy, (long)getpid(), config->socket_path, LATC_BUILD_ID);
    size_t length = strlen(owner);
    /* Change the policy only for an explicit live-cache transition. */
    size_t offset = known && existing[0] == policy ? sizeof(existing) : 0;
    if (pwrite(fd, owner + offset, length - offset, offset) != (ssize_t)(length - offset) ||
        ftruncate(fd, length) ||
        fsync(fd)) {
        fail(error, error_size, "cannot record cache owner in %s: %s", path,
             strerror(errno));
        close(fd);
        g_free(owner);
        g_free(path);
        return -1;
    }
    g_free(owner);
    g_free(path);
    return fd;
}

static int mark_single_warm(const LatcdConfig *config)
{
    char policy;
    if (pread(config->cache_owner, &policy, 1, 0) != 1) return -1;
    if (policy == LATCD_CACHE_SINGLE_WARM || policy == LATCD_CACHE_SINGLE_LIVE) {
        return fsync(config->cache_owner);
    }
    if (policy != LATCD_CACHE_SINGLE_COLD) {
        errno = EINVAL;
        return -1;
    }
    policy = LATCD_CACHE_SINGLE_WARM;
    if (pwrite(config->cache_owner, &policy, 1, 0) != 1) return -1;
    return fsync(config->cache_owner);
}

static int validate_x86_elf(int fd, uint64_t file_size, char *error,
                            size_t error_size)
{
    Elf64_Ehdr header;
    if (file_size < sizeof(header) ||
        pread(fd, &header, sizeof(header), 0) != sizeof(header)) {
        return fail(error, error_size, "source is too small for an ELF header");
    }
    if (memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_machine != EM_X86_64 ||
        (header.e_type != ET_EXEC && header.e_type != ET_DYN) ||
        header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
        header.e_phoff > file_size ||
        header.e_phnum > (file_size - header.e_phoff) / sizeof(Elf64_Phdr)) {
        return fail(error, error_size,
                    "source is not a supported x86-64 executable ELF");
    }
    int executable_load = 0;
    for (uint16_t i = 0; i < header.e_phnum; i++) {
        Elf64_Phdr program;
        off_t offset = header.e_phoff + (off_t)i * sizeof(program);
        if (pread(fd, &program, sizeof(program), offset) != sizeof(program) ||
            program.p_offset > file_size ||
            program.p_filesz > file_size - program.p_offset) {
            return fail(error, error_size, "source ELF program headers are invalid");
        }
        if (program.p_type == PT_LOAD && (program.p_flags & PF_X)) {
            executable_load = 1;
        }
    }
    if (!executable_load) {
        return fail(error, error_size, "source ELF has no executable PT_LOAD");
    }
    return 0;
}

static uint32_t source_key_flags(bool pe32)
{
    return LAT_AOT_TB_PARALLEL | (pe32 ? 0 : LAT_AOT_TB_CODE64);
}

/* A mode output opts into PE32; other callers retain the PE32+ boundary. */
static int validate_x86_source(int fd, uint64_t size, bool *pe32,
                               char *error, size_t error_size)
{
    if (pe32) *pe32 = false;
    if (lat_pe_image_has_magic_fd_v2(fd)) {
        LatPeImageV2 image;
        if (pe32) {
            int result = lat_pe_image_read_x86_fd_v2(fd, &image, error, error_size);
            if (!result) *pe32 = image.machine == LAT_PE_MACHINE_I386;
            return result;
        }
        return lat_pe_image_read_fd_v2(fd, &image, error, error_size);
    }
    return validate_x86_elf(fd, size, error, error_size);
}

static int metadata_equal(const struct stat *before, const struct stat *after)
{
    return before->st_dev == after->st_dev &&
           before->st_ino == after->st_ino &&
           before->st_size == after->st_size &&
           before->st_mtim.tv_sec == after->st_mtim.tv_sec &&
           before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
           before->st_ctim.tv_sec == after->st_ctim.tv_sec &&
           before->st_ctim.tv_nsec == after->st_ctim.tv_nsec;
}

static int snapshot_source(int source_fd, const char *temporary_dir,
                           uint64_t max_input, char **snapshot_path,
                           uint8_t digest[32], struct stat *identity, bool *pe32,
                           char *error, size_t error_size)
{
    struct stat before;
    int flags = fcntl(source_fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY ||
        fstat(source_fd, &before) || !S_ISREG(before.st_mode) ||
        before.st_size < 0 || (uint64_t)before.st_size > max_input) {
        return fail(error, error_size,
                    "source descriptor must be a bounded read-only regular file");
    }
    if (validate_x86_source(source_fd, before.st_size, pe32, error, error_size)) {
        return -1;
    }
    char *path = g_build_filename(temporary_dir, "source-XXXXXX", NULL);
    int output = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    if (output < 0) {
        g_free(path);
        return fail(error, error_size, "cannot create source snapshot: %s",
                    strerror(errno));
    }
    LatFileDigest *checksum = lat_file_digest_new();
    unsigned char buffer[128 * 1024];
    off_t offset = 0;
    int result = -1;
    while ((uint64_t)offset < (uint64_t)before.st_size) {
        size_t wanted = sizeof(buffer);
        if (wanted > (uint64_t)before.st_size - (uint64_t)offset) {
            wanted = before.st_size - offset;
        }
        ssize_t count = pread(source_fd, buffer, wanted, offset);
        if (count <= 0) {
            fail(error, error_size, "cannot read source descriptor: %s",
                 count < 0 ? strerror(errno) : "unexpected end of file");
            goto out;
        }
        ssize_t written = 0;
        while (written < count) {
            ssize_t part = write(output, buffer + written, count - written);
            if (part < 0 && errno == EINTR) {
                continue;
            }
            if (part <= 0) {
                fail(error, error_size, "cannot write source snapshot: %s",
                     strerror(errno));
                goto out;
            }
            written += part;
        }
        lat_file_digest_update(checksum, buffer, count);
        offset += count;
    }
    struct stat after;
    if (fstat(source_fd, &after) || !metadata_equal(&before, &after)) {
        fail(error, error_size, "source changed while creating snapshot");
        goto out;
    }
    if (fsync(output)) {
        fail(error, error_size, "cannot sync source snapshot: %s",
             strerror(errno));
        goto out;
    }
    gsize digest_size = 32;
    lat_file_digest_get(checksum, digest, &digest_size);
    if (identity) {
        *identity = before;
    }
    *snapshot_path = path;
    path = NULL;
    result = 0;
out:
    lat_file_digest_free(checksum);
    close(output);
    if (path) {
        unlink(path);
        g_free(path);
    }
    return result;
}

static int hash_source(int source_fd, uint64_t max_input, uint8_t digest[32],
                       bool allow_pe32, char *error, size_t error_size)
{
    struct stat before;
    int flags = fcntl(source_fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY ||
        fstat(source_fd, &before) || !S_ISREG(before.st_mode) ||
        before.st_size < 0 || (uint64_t)before.st_size > max_input) {
        return fail(error, error_size,
                    "source descriptor must be a bounded read-only regular file");
    }
    bool pe32;
    if (validate_x86_source(source_fd, before.st_size,
                            allow_pe32 ? &pe32 : NULL, error, error_size)) {
        return -1;
    }
    LatFileDigest *checksum = lat_file_digest_new();
    unsigned char buffer[128 * 1024];
    off_t offset = 0;
    while ((uint64_t)offset < (uint64_t)before.st_size) {
        size_t wanted = sizeof(buffer);
        if (wanted > (uint64_t)before.st_size - (uint64_t)offset) {
            wanted = before.st_size - offset;
        }
        ssize_t count = pread(source_fd, buffer, wanted, offset);
        if (count <= 0) {
            lat_file_digest_free(checksum);
            return fail(error, error_size,
                        "cannot read source descriptor: %s",
                        count < 0 ? strerror(errno) : "unexpected end of file");
        }
        lat_file_digest_update(checksum, buffer, count);
        offset += count;
    }
    struct stat after;
    if (fstat(source_fd, &after) || !metadata_equal(&before, &after)) {
        lat_file_digest_free(checksum);
        return fail(error, error_size, "source changed while hashing");
    }
    gsize digest_size = 32;
    lat_file_digest_get(checksum, digest, &digest_size);
    lat_file_digest_free(checksum);
    return 0;
}

static bool trusted_identities_enabled(void)
{
    const char *value = getenv("LATCD_TRUSTED_CACHE_IDENTITIES");
    return !value || !strcmp(value, "1");
}

static bool trusted_pe_source_stat(const struct stat *st)
{
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() &&
        st->st_nlink == 1 && !(st->st_mode & 0222);
}

static char *file_identity_name(const struct stat *status)
{
    return g_strdup_printf(
        "%llx-%llx-%llx-%llx-%lx-%llx-%lx" LAT_FILE_DIGEST_SUFFIX,
        (unsigned long long)status->st_dev,
        (unsigned long long)status->st_ino,
        (unsigned long long)status->st_size,
        (unsigned long long)status->st_mtim.tv_sec,
        (unsigned long)status->st_mtim.tv_nsec,
        (unsigned long long)status->st_ctim.tv_sec,
        (unsigned long)status->st_ctim.tv_nsec);
}

static bool publish_file_digest_record(const LatcdConfig *config,
                                       bool native_module, const char *prefix,
                                       const struct stat *status,
                                       const uint8_t digest[32])
{
    char error[128];
    char *directory = g_build_filename(config->cache_dir,
        native_module ? ".native-identities" : ".identities", NULL);
    if (ensure_private_directory(directory, error, sizeof(error))) {
        g_free(directory);
        return false;
    }
    g_autofree char *identity = file_identity_name(status);
    char *name = g_strconcat(prefix, identity, NULL);
    char *final = g_build_filename(directory, name, NULL);
    char *temporary = g_strdup_printf("%s.tmp.%ld", final, (long)getpid());
    bool published = false;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                  O_NOFOLLOW, 0600);
    if (fd >= 0) {
        static const char digits[] = "0123456789abcdef";
        char text[65];
        for (size_t i = 0; i < 32; i++) {
            text[i * 2] = digits[digest[i] >> 4];
            text[i * 2 + 1] = digits[digest[i] & 15];
        }
        text[64] = '\n';
        if (write(fd, text, sizeof(text)) == sizeof(text) && !fsync(fd)) {
            close(fd);
            fd = -1;
            if (!rename(temporary, final)) {
                published = !sync_directory(directory, error, sizeof(error));
            }
        }
        if (fd >= 0) close(fd);
        unlink(temporary);
    }
    g_free(temporary);
    g_free(final);
    g_free(name);
    g_free(directory);
    return published;
}

static bool publish_file_identity(const LatcdConfig *config, bool native_module,
                                  const struct stat *status,
                                  const uint8_t digest[32])
{
    return publish_file_digest_record(config, native_module, "", status, digest);
}

static int open_native_identity_directory(const LatcdConfig *config)
{
    g_autofree char *path = g_build_filename(config->cache_dir, ".native-identities", NULL);
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 0077)) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool file_identity_matches(int dir, const char *name, const uint8_t digest[32])
{
    int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st;
    char expected[65], actual[65];
    digest_hex(digest, expected);
    expected[64] = '\n';
    bool matches = !fstat(fd, &st) && S_ISREG(st.st_mode) &&
        st.st_uid == geteuid() && !(st.st_mode & 0077) && st.st_nlink == 1 &&
        st.st_size == (off_t)sizeof(actual) &&
        read(fd, actual, sizeof(actual)) == (ssize_t)sizeof(actual) &&
        !memcmp(actual, expected, sizeof(actual));
    close(fd);
    return matches;
}

static void backfill_native_identity(const LatcdConfig *config, const struct stat *before,
                                     int fd, const uint8_t digest[32])
{
    struct stat after;
    if (fstat(fd, &after) || !metadata_equal(before, &after)) return;
    int dir = open_native_identity_directory(config);
    bool present = false;
    if (dir >= 0) {
        g_autofree char *name = file_identity_name(&after);
        present = file_identity_matches(dir, name, digest);
        close(dir);
    }
    if (!present) publish_file_identity(config, true, &after, digest);
}

static void retire_native_identity(const LatcdConfig *config, const struct stat *identity,
                                    const uint8_t digest[32])
{
    int dir = open_native_identity_directory(config);
    if (dir < 0) return;
    g_autofree char *name = file_identity_name(identity);
    if (file_identity_matches(dir, name, digest) && !unlinkat(dir, name, 0)) {
        fsync(dir);
    }
    close(dir);
}

static int journal_build_id(uint8_t build[32]);

static char *pe_config_path(const LatcdConfig *config, const uint8_t digest[32])
{
    char hex[65];
    digest_hex(digest, hex);
    g_autofree char *name = g_strdup_printf("%s.pe-config", hex);
    return g_build_filename(config->cache_dir, ".tbsets", name, NULL);
}

static ssize_t read_pe_config(const char *path, void *bytes, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    ssize_t count = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 &&
        (uint64_t)st.st_size <= capacity) {
        count = pread(fd, bytes, st.st_size, 0);
        if (count != st.st_size) count = -1;
    }
    close(fd);
    if (count < 0) errno = EINVAL;
    return count;
}

static int admit_pe_config(const LatcdConfig *config, const uint8_t digest[32],
                           uint8_t *bytes, size_t size, char *error, size_t len)
{
    if (!size) {
        const char *override = getenv("LATC_PE_TARGET_CONFIG");
        ssize_t count = override && *override ?
            read_pe_config(override, bytes, LAT_AOT_V2_PE_CONFIG_CAPACITY) : -1;
        if (count < 0) return fail(error, len, "missing PE submission configuration");
        size = count;
    }
    LatTranslationConfig decoded;
    uint8_t build[32];
    if (journal_build_id(build) ||
        lat_translation_config_decode(bytes, size, build, &decoded, error, len) ||
        decoded.guest_abi != LAT_CONFIG_ABI_X86_64 || decoded.native_replay_domain ||
        decoded.values[LAT_CONFIG_LEGACY_AOT] || !decoded.values[LAT_CONFIG_PARALLEL]) {
        return fail(error, len, "invalid PE submission configuration");
    }
    g_autofree char *path = pe_config_path(config, digest);
    uint8_t existing[LAT_AOT_V2_PE_CONFIG_CAPACITY];
    ssize_t count = read_pe_config(path, existing, sizeof(existing));
    if (count >= 0 || errno != ENOENT) {
        return count == (ssize_t)size && !memcmp(bytes, existing, size) ? 0 :
            fail(error, len, "PE configuration differs from the cache; use a separate cache");
    }

    /* A source's canonical TB keys and current module share this identity. */
    g_autofree char *directory = g_path_get_dirname(path);
    char hex[65];
    digest_hex(digest, hex);
    g_autofree char *current_name = g_strdup_printf("%s.current", hex);
    g_autofree char *known_name = g_strdup_printf("%s.tbset", hex);
    g_autofree char *current = g_build_filename(config->cache_dir, current_name, NULL);
    g_autofree char *known = g_build_filename(directory, known_name, NULL);
    if (g_file_test(current, G_FILE_TEST_EXISTS) ||
        g_file_test(known, G_FILE_TEST_EXISTS)) {
        return fail(error, len, "existing PE cache has no configuration binding");
    }
    if (ensure_private_directory(directory, error, len)) return -1;
    g_autofree char *tmp = g_build_filename(directory, "pe-config-XXXXXX", NULL);
    int fd = g_mkstemp_full(tmp, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return fail(error, len, "cannot create PE configuration snapshot");
    bool ok = write(fd, bytes, size) == (ssize_t)size && !fchmod(fd, 0400) && !fsync(fd);
    if (close(fd)) ok = false;
    if (ok) ok = !link(tmp, path);
    unlink(tmp);
    if (!ok) return fail(error, len, "cannot publish PE configuration snapshot");
    return sync_directory(directory, error, len);
}

static int snapshot_tbset(int tbset_fd, const char *source_path,
                          const char *temporary_dir,
                          const uint8_t source_digest[32],
                          bool pe32,
                          const LatcdConfig *admission_config,
                          const char *journal_config_path,
                          char **snapshot_path,
                          char *error, size_t error_size)
{
    struct stat status;
    int flags = fcntl(tbset_fd, F_GETFL);
    int seals = fcntl(tbset_fd, F_GET_SEALS);
    bool immutable = seals >= 0 && (seals & F_SEAL_WRITE);
    if (flags < 0 || (!immutable && (flags & O_ACCMODE) != O_RDONLY) ||
        fstat(tbset_fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_size <= 0 || status.st_size > 64 * 1024 * 1024) {
        return fail(error, error_size,
                    "TB set descriptor must be a bounded read-only regular file");
    }
    int source_fd = open(source_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (source_fd < 0) {
        return fail(error, error_size, "cannot open TB set source");
    }
    LatPeImageV2 pe_image;
    bool pe = lat_pe_image_has_magic_fd_v2(source_fd);
    Elf64_Ehdr header = {0};
    g_autofree Elf64_Phdr *phdrs = NULL;
    uint64_t load_base = UINT64_MAX;
    if (pe) {
        int result = pe32 ? lat_pe_image_read_x86_fd_v2(source_fd, &pe_image,
                              error, error_size) :
                            lat_pe_image_read_fd_v2(source_fd, &pe_image,
                              error, error_size);
        close(source_fd);
        if (result) {
            return -1;
        }
        if (pe32 != (pe_image.machine == LAT_PE_MACHINE_I386)) {
            return fail(error, error_size, "PE exact source mode mismatch");
        }
    } else {
        if (pe32) {
            close(source_fd);
            return fail(error, error_size, "PE exact source mode mismatch");
        }
        if (pread(source_fd, &header, sizeof(header), 0) != sizeof(header) ||
            header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum ||
            header.e_phnum > 4096) {
            close(source_fd);
            return fail(error, error_size, "cannot validate TB set source ELF");
        }
        size_t phdr_size = header.e_phnum * sizeof(Elf64_Phdr);
        phdrs = g_malloc(phdr_size);
        ssize_t count = pread(source_fd, phdrs, phdr_size, header.e_phoff);
        close(source_fd);
        if (count != (ssize_t)phdr_size) {
            return fail(error, error_size, "cannot read TB set source segments");
        }
        for (uint16_t i = 0; i < header.e_phnum; i++) {
            if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_memsz &&
                phdrs[i].p_vaddr < load_base) {
                load_base = phdrs[i].p_vaddr;
            }
        }
        if (load_base == UINT64_MAX) {
            return fail(error, error_size,
                        "TB set source ELF has no loadable segments");
        }
    }

    LatTbKeySet set;
    uint8_t pe_config[LAT_AOT_V2_PE_CONFIG_CAPACITY];
    size_t pe_config_size = 0;
    int read_result = pe && admission_config ?
        lat_tb_key_set_read_submission_fd(tbset_fd, source_digest, &set,
            pe_config, sizeof(pe_config), &pe_config_size, error, error_size) :
        lat_tb_key_set_read_fd_mode(tbset_fd, source_digest,
            source_key_flags(pe32), &set, error, error_size);
    if (read_result) {
        return -1;
    }
    if (pe && admission_config && journal_config_path) {
        ssize_t size = read_pe_config(journal_config_path, pe_config,
                                      sizeof(pe_config));
        if (size < 0) {
            lat_tb_key_set_destroy(&set);
            return fail(error, error_size,
                        "cannot read the PE journal configuration");
        }
        pe_config_size = size;
    }
    if ((pe32 || (pe && admission_config)) && !set.count) {
        lat_tb_key_set_destroy(&set);
        return fail(error, error_size, "PE submission requires observed keys");
    }
    for (size_t record = 0; record < set.count; record++) {
        uint64_t rva = set.keys[record].guest_rva;
        bool executable = pe && lat_pe_image_exec_offset_v2(&pe_image, rva,
                                                             NULL, NULL);
        for (uint16_t i = 0; !pe && i < header.e_phnum; i++) {
            uint64_t segment_rva = phdrs[i].p_vaddr - load_base;
            if (phdrs[i].p_type == PT_LOAD && (phdrs[i].p_flags & PF_X) &&
                phdrs[i].p_vaddr >= load_base && rva >= segment_rva &&
                rva - segment_rva < phdrs[i].p_memsz) {
                executable = true;
                break;
            }
        }
        if (!executable) {
            lat_tb_key_set_destroy(&set);
            return fail(error, error_size,
                        "TB key record %zu is outside executable segments",
                        record);
        }
    }
    char *path = g_build_filename(temporary_dir, "tbset-XXXXXX", NULL);
    int output_fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    if (output_fd < 0) {
        unlink(path);
        g_free(path);
        lat_tb_key_set_destroy(&set);
        return fail(error, error_size, "cannot snapshot TB set: %s",
                    strerror(errno));
    }
    int result = lat_tb_key_set_write_fd_mode(output_fd, &set,
        source_key_flags(pe32), error, error_size) ||
                 fsync(output_fd);
    if (close(output_fd)) result = -1;
    output_fd = -1;
    lat_tb_key_set_destroy(&set);
    if (!result && pe && admission_config) {
        result = admit_pe_config(admission_config, source_digest,
                                 pe_config, pe_config_size, error, error_size);
    }
    if (result) {
        if (output_fd >= 0) close(output_fd);
        unlink(path);
        g_free(path);
        if (!error[0]) fail(error, error_size,
                            "cannot persist TB key set snapshot");
        return -1;
    }
    *snapshot_path = path;
    return 0;
}

static char *configured_tbset_name(const char *source, const uint8_t config[32],
                                  bool static_requests)
{
    char config_hex[65];
    digest_hex(config, config_hex);
    return g_strdup_printf("%s-%s%s.tbset", source, config_hex,
                           static_requests ? ".static" : "");
}

static int merge_tbset_configured(const LatcdConfig *config, const uint8_t digest[32],
                       const LatcdEffectiveConfig *effective, bool static_requests,
                       bool pe32, const char *incoming, char **canonical, bool *changed,
                       char *error, size_t error_size)
{
    if (changed) *changed = false;
    char source_hex[65];
    digest_hex(digest, source_hex);
    char *directory = g_build_filename(config->cache_dir, ".tbsets", NULL);
    if (ensure_private_directory(directory, error, error_size)) {
        g_free(directory);
        return -1;
    }
    char *name = effective ? configured_tbset_name(source_hex, effective->digest,
                                                   static_requests) :
                             g_strdup_printf("%s.tbset", source_hex);
    char *final = g_build_filename(directory, name, NULL);
    g_free(name);
    LatTbKeySet incoming_set = {0};
    LatTbKeySet existing = {0};
    LatTbKeySet merged = {0};
    pthread_mutex_lock(&cache_lock);
    uint32_t key_flags = source_key_flags(pe32);
    int result = lat_tb_key_set_read_file_mode(incoming, digest, NULL, key_flags,
                                               &incoming_set, error, error_size);
    if (!result && lat_tb_key_set_read_file_mode(final, digest, NULL, key_flags,
                                                 &existing, error, error_size)) {
        if (errno != ENOENT) {
            result = -1;
        } else {
            memset(&existing, 0, sizeof(existing));
            memcpy(existing.source_sha256, digest, 32);
            error[0] = '\0';
        }
    }
    uint64_t original_count = existing.count;
    uint64_t original_sequence = existing.sequence;
    if (!result && !effective) {
        LatcdCurrentManifest manifest = {0};
        if (!current_manifest_read(config, source_hex, &manifest) &&
            *manifest.tbset &&
            persisted_manifest_valid(config, source_hex, digest)) {
            char *published = g_build_filename(config->cache_dir,
                                                manifest.tbset, NULL);
            LatTbKeySet published_set = {0}, complete = {0};
            result = lat_tb_key_set_read_file(published, digest, &published_set,
                                              error, error_size);
            if (!result) {
                result = lat_tb_key_set_union(&existing, &published_set,
                                               &complete, error, error_size);
            }
            if (!result) {
                lat_tb_key_set_destroy(&existing);
                existing = complete;
            }
            lat_tb_key_set_destroy(&published_set);
            g_free(published);
        }
        current_manifest_clear(&manifest);
    }
    if (!result) {
        result = lat_tb_key_set_union_mode(&existing, &incoming_set, key_flags,
                                           &merged, error, error_size);
    }
    char *temporary = NULL;
    if (!result) {
        bool content_changed = merged.count != original_count;
        merged.sequence = content_changed ? original_sequence + 1 :
                                            original_sequence;
        if (changed) *changed = content_changed;
        if (!content_changed) goto merged_done;
        temporary = g_build_filename(directory, "tbset-XXXXXX", NULL);
        int fd = g_mkstemp_full(temporary, O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) {
            result = fail(error, error_size, "cannot create canonical TB set");
        } else {
            if (lat_tb_key_set_write_fd_mode(fd, &merged, key_flags,
                                              error, error_size) ||
                fsync(fd)) result = -1;
            if (close(fd)) result = -1;
            if (!result && rename(temporary, final)) {
                result = -1;
            } else if (!result) {
                result = sync_directory(directory, error, error_size);
            }
            if (result && !error[0]) {
                fail(error, error_size, "cannot publish canonical TB set: %s",
                     strerror(errno));
            }
        }
    }
merged_done:
    if (result && temporary) unlink(temporary);
    pthread_mutex_unlock(&cache_lock);
    lat_tb_key_set_destroy(&incoming_set);
    lat_tb_key_set_destroy(&existing);
    lat_tb_key_set_destroy(&merged);
    g_free(temporary);
    g_free(directory);
    if (result) {
        g_free(final);
        return -1;
    }
    *canonical = final;
    return 0;
}

static int merge_tbset(const LatcdConfig *config, const uint8_t digest[32],
                       const char *incoming, char **canonical, bool *changed,
                       char *error, size_t error_size)
{
    return merge_tbset_configured(config, digest, NULL, false, false, incoming, canonical, changed,
                                  error, error_size);
}

static int prepare_compile_delta(const LatcdConfig *config,
                                 const uint8_t digest[32],
                                 const char *known_path, char **delta_path,
                                 bool *has_base, bool *empty,
                                 char *error, size_t error_size)
{
    LatTbKeySet known = {0};
    LatTbKeySet delta = {0};
    *delta_path = NULL;
    *has_base = false;
    *empty = false;
    int result = lat_tb_key_set_read_file(known_path, digest, &known,
                                           error, error_size);
    if (!result) {
        char source_hex[65];
        digest_hex(digest, source_hex);
        LatcdCurrentManifest manifest = {0};
        char *module_path = NULL;
        char *native_path = NULL;
        char *published_path = NULL;
        LatAotModuleInfoV2 info;
        pthread_mutex_lock(&cache_lock);
        bool current_valid = !current_manifest_read(
            config, source_hex, &manifest) && *manifest.tbset;
        if (current_valid) {
            *has_base = true;
            module_path = g_build_filename(config->cache_dir,
                                            manifest.module, NULL);
            native_path = g_build_filename(config->cache_dir,
                                            manifest.native, NULL);
            published_path = g_build_filename(config->cache_dir,
                                               manifest.tbset, NULL);
            current_valid = cached_module_inspect(module_path, digest, &info) &&
                !access(native_path, R_OK) && !access(published_path, R_OK);
        }
        if (current_valid) {
            result = lat_aot_v2_module_missing_tbset_file(
                module_path, known_path, &info, &delta, error, error_size);
        } else {
            delta = known;
            memset(&known, 0, sizeof(known));
        }
        pthread_mutex_unlock(&cache_lock);
        g_free(published_path);
        g_free(native_path);
        g_free(module_path);
        current_manifest_clear(&manifest);
    }
    if (!result && !delta.count) {
        *empty = true;
    } else if (!result) {
        char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
        char *path = g_build_filename(temporary_dir, "delta-XXXXXX", NULL);
        int fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
        g_free(temporary_dir);
        delta.sequence = known.sequence;
        if (fd < 0 || lat_tb_key_set_write_fd(fd, &delta,
                                               error, error_size) ||
            (!config->flush_only && fsync(fd))) {
            if (fd >= 0) close(fd);
            unlink(path);
            g_free(path);
            result = -1;
        } else {
            close(fd);
            *delta_path = path;
        }
    }
    lat_tb_key_set_destroy(&known);
    lat_tb_key_set_destroy(&delta);
    return result;
}

/* Keep failed static discoveries out of the runtime collection, while
 * retaining keys already collected or published for this ELF. */
static int prepare_static_tbset(const LatcdConfig *config,
                                const uint8_t digest[32], const char *incoming,
                                char **output, char *error, size_t error_size)
{
    char hex[65];
    digest_hex(digest, hex);
    char *name = g_strdup_printf("%s.tbset", hex);
    char *known = g_build_filename(config->cache_dir, ".tbsets", name, NULL);
    LatcdCurrentManifest manifest = {0};
    LatTbKeySet complete = {0};
    int result = lat_tb_key_set_read_file(incoming, digest, &complete,
                                         error, error_size);
    pthread_mutex_lock(&cache_lock);
    char *published = NULL;
    if (!current_manifest_read(config, hex, &manifest) && *manifest.tbset &&
        persisted_manifest_valid(config, hex, digest)) {
        published = g_build_filename(config->cache_dir, manifest.tbset, NULL);
    }
    const char *paths[] = { known, published };
    for (size_t i = 0; !result && i < G_N_ELEMENTS(paths); i++) {
        if (!paths[i]) continue;
        LatTbKeySet existing = {0}, merged = {0};
        if (lat_tb_key_set_read_file(paths[i], digest, &existing,
                                      error, error_size)) {
            if (errno != ENOENT) result = -1;
            else error[0] = '\0';
        } else {
            result = lat_tb_key_set_union(&complete, &existing, &merged,
                                          error, error_size);
            if (!result) {
                lat_tb_key_set_destroy(&complete);
                complete = merged;
            }
        }
        lat_tb_key_set_destroy(&existing);
    }
    pthread_mutex_unlock(&cache_lock);
    if (!result) {
        char *path = g_build_filename(config->cache_dir, ".tmp",
                                      "static-XXXXXX", NULL);
        int fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0 || lat_tb_key_set_write_fd(fd, &complete,
                                              error, error_size)) {
            result = -1;
        }
        if (fd >= 0 && close(fd)) result = -1;
        if (result) {
            unlink(path);
            g_free(path);
        } else {
            *output = path;
        }
    }
    lat_tb_key_set_destroy(&complete);
    current_manifest_clear(&manifest);
    g_free(published);
    g_free(known);
    g_free(name);
    return result;
}

static uint64_t tbset_record_count(const char *path,
                                   const uint8_t digest[32])
{
    if (!path) return UINT64_MAX;
    LatTbKeySet keys = {0};
    char error[128] = {0};
    int result = lat_tb_key_set_read_file(path, digest, &keys,
                                           error, sizeof(error));
    uint64_t count = result ? UINT64_MAX : keys.count;
    lat_tb_key_set_destroy(&keys);
    return count;
}

static uint32_t compiler_thread_count(const LatcdConfig *config,
                                      const char *tbset)
{
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t count = online > 0 ? (uint32_t)online : 1u;
    count = MAX(1u, MIN(8u, count / config->workers));
    struct stat tbset_status;
    if (count == 1 && tbset && !stat(tbset, &tbset_status) &&
        tbset_status.st_size >= 512 * 1024) {
        count = 2;
    }
    return count;
}

static uint32_t online_cpu_count(void)
{
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    return online > 0 ? (uint32_t)online : 1u;
}

static void compiler_limits(const LatcdConfig *config)
{
    struct rlimit inherited_cpu;
    rlim_t cpu_seconds = config->cpu_seconds;
    if (!getrlimit(RLIMIT_CPU, &inherited_cpu) &&
        inherited_cpu.rlim_max != RLIM_INFINITY && cpu_seconds > inherited_cpu.rlim_max) {
        cpu_seconds = inherited_cpu.rlim_max;
    }
    struct rlimit cpu = {cpu_seconds, cpu_seconds};
    struct rlimit memory = {config->address_space_limit, config->address_space_limit};
    struct rlimit descriptors = {config->open_files, config->open_files};
    if (setrlimit(RLIMIT_CPU, &cpu) || setrlimit(RLIMIT_AS, &memory) ||
        setrlimit(RLIMIT_NOFILE, &descriptors)) {
        _exit(126);
    }
    if (config->file_size_limit != UINT64_MAX) {
        struct rlimit file;
        if (getrlimit(RLIMIT_FSIZE, &file)) _exit(126);
        file.rlim_max = MIN(file.rlim_max, config->file_size_limit);
        file.rlim_cur = MIN(file.rlim_cur, file.rlim_max);
        if (setrlimit(RLIMIT_FSIZE, &file)) _exit(126);
    }
}

static bool single_candidate_unchanged(const char *path, const struct stat *id)
{
    struct stat named;
    return !lstat(path, &named) && named.st_dev == id->st_dev &&
        named.st_ino == id->st_ino && named.st_mode == id->st_mode &&
        named.st_uid == id->st_uid && named.st_nlink == id->st_nlink &&
        named.st_size == id->st_size &&
        named.st_mtim.tv_sec == id->st_mtim.tv_sec &&
        named.st_mtim.tv_nsec == id->st_mtim.tv_nsec &&
        named.st_ctim.tv_sec == id->st_ctim.tv_sec &&
        named.st_ctim.tv_nsec == id->st_ctim.tv_nsec;
}

static bool single_candidate_inspect(int fd, const LatTbKeySet *requests,
    const LatcdEffectiveConfig *effective, uint8_t digest[32],
    char *error, size_t error_size)
{
    LatAotExpectedV2 expected = {
        .available_features = LAT_AOT_FEATURE_LBT | LAT_AOT_FEATURE_LSX | LAT_AOT_FEATURE_LASX,
    };
    memcpy(expected.source_sha256, requests->source_sha256, 32);
    expected_codegen_id(expected.codegen_id);
    LatTbKeySet embedded = {0};
    LatAotModuleInfoV2 info;
    bool exact = !lat_aot_v2_module_inspect_single_candidate_fd(fd, &expected,
        effective->digest, requests->sequence, &info, &embedded, digest,
        error, error_size) && embedded.count == requests->count &&
        !memcmp(embedded.keys, requests->keys, embedded.count * sizeof(*embedded.keys));
    lat_tb_key_set_destroy(&embedded);
    if (!exact && !error[0]) {
        fail(error, error_size, "embedded requests differ from accepted TBSET");
    }
    return exact;
}

static bool single_publication_has_headroom(void)
{
    const uint64_t minimum_kib = UINT64_C(2) << 20;
    struct rlimit limit;
    if (getrlimit(RLIMIT_AS, &limit) ||
        (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < minimum_kib * 1024)) {
        return false;
    }
    FILE *meminfo = fopen("/proc/meminfo", "re");
    if (!meminfo) return false;
    bool enough = false;
    char line[256];
    while (fgets(line, sizeof(line), meminfo)) {
        uint64_t available;
        if (sscanf(line, "MemAvailable: %" SCNu64 " kB", &available) == 1) {
            enough = available >= minimum_kib;
            break;
        }
    }
    fclose(meminfo);
    return enough;
}

static gpointer sync_finished_candidate(gpointer opaque)
{
    LatcdSingleCandidate *candidate = opaque;
    int64_t started = g_get_monotonic_time();
    int status;
    do {
        status = fsync(candidate->fd);
    } while (status && errno == EINTR);
    candidate->sync_errno = status ? errno : 0;
    if (compile_timing_enabled()) {
        fprintf(stderr, "latcd: candidate early fsync start_us=%" PRIi64
                " elapsed_us=%" PRIi64 " status=%s\n", started,
                g_get_monotonic_time() - started, status ? "failed" : "ok");
    }
    return NULL;
}

static void inspect_compiler_candidate(int socket_fd, const char *path,
                                       LatcdSingleCandidate *candidate)
{
    char ready;
    int received;
    struct iovec payload = {.iov_base = &ready, .iov_len = sizeof(ready)};
    union {
        struct cmsghdr align;
        char buffer[CMSG_SPACE(sizeof(received))];
    } control;
    struct msghdr message = {
        .msg_iov = &payload, .msg_iovlen = 1,
        .msg_control = control.buffer, .msg_controllen = CMSG_LEN(sizeof(received)),
    };
    ssize_t size;
    do {
        size = recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    } while (size < 0 && errno == EINTR);
    if (size < 0) return;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (!header || header->cmsg_level != SOL_SOCKET ||
        header->cmsg_type != SCM_RIGHTS || header->cmsg_len != CMSG_LEN(sizeof(received))) {
        return;
    }
    memcpy(&received, CMSG_DATA(header), sizeof(received));
    candidate->fd = received;
    struct stat *id = &candidate->identity;
    int flags = fcntl(received, F_GETFL);
    if (size != 1 || ready != 'M' || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        flags < 0 || (flags & O_ACCMODE) != O_RDONLY || fstat(received, id) ||
        !S_ISREG(id->st_mode) || id->st_uid != geteuid() || id->st_nlink != 1 ||
        id->st_size <= 0 || (id->st_mode & 07777) != 0444 ||
        !single_candidate_unchanged(path, id)) {
        fail(candidate->error, sizeof(candidate->error), "invalid compiler candidate handoff");
        return;
    }
    if (!single_publication_has_headroom()) {
        if (compile_timing_enabled()) {
            fprintf(stderr, "latcd: serial candidate inspect reason=resource_headroom\n");
        }
        close(received);
        candidate->fd = -1;
        return;
    }
    /* Only acknowledge the handoff once both readers can use the pinned inode. */
    ssize_t ack;
    do {
        ack = send(socket_fd, "A", 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (ack < 0 && errno == EINTR);
    if (ack != 1) {
        fail(candidate->error, sizeof(candidate->error), "cannot acknowledge compiler candidate");
        return;
    }
    /* Only the finished, pinned inode is synced early. The commit point
     * still depends on both checks, compiler success, and a successful sync. */
    GThread *flusher = NULL;
    if (id->st_size >= LATCD_EARLY_MODULE_SYNC_MIN) {
        flusher = g_thread_try_new("aot-module-sync", sync_finished_candidate,
                                   candidate, NULL);
    }
    int64_t start = g_get_monotonic_time();
    candidate->valid = single_candidate_inspect(received, candidate->requests,
        candidate->effective, candidate->digest, candidate->error, sizeof(candidate->error));
    if (compile_timing_enabled()) {
        fprintf(stderr, "latcd: candidate early inspect start_us=%" PRIi64
                " elapsed_us=%" PRIi64 " status=%s\n", start,
                g_get_monotonic_time() - start, candidate->valid ? "ok" : "failed");
    }
    if (flusher) {
        g_thread_join(flusher);
        candidate->sync_attempted = true;
    }
}

#define LATCD_SCRATCH_PREFIX "latcd-job."
#define LATCD_SCRATCH_OWNER ".latcd-owner"

typedef struct LatcdScratchOwner {
    dev_t pidns_dev;
    ino_t pidns_ino;
    pid_t group;
} LatcdScratchOwner;

static const char *compiler_scratch_root(void)
{
    const char *root = getenv("LATCD_COMPILE_TMPDIR");
    return root && *root ? root : access("/dev/shm", W_OK | X_OK) == 0 ?
           "/dev/shm" : "/tmp";
}

static bool remove_scratch_entries(int dir, dev_t device, bool root)
{
    int scan = fcntl(dir, F_DUPFD_CLOEXEC, 3);
    if (scan < 0) return false;
    DIR *entries = fdopendir(scan);
    if (!entries) {
        close(scan);
        return false;
    }
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(entries);
        if (!entry) {
            ok = !errno;
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..") ||
            (root && !strcmp(name, LATCD_SCRATCH_OWNER))) continue;
        struct stat st;
        if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW)) {
            ok = false;
        } else if (S_ISDIR(st.st_mode)) {
            int child = st.st_dev == device ?
                openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
            ok = child >= 0 && remove_scratch_entries(child, device, false) &&
                !unlinkat(dir, name, AT_REMOVEDIR);
            if (child >= 0) close(child);
        } else {
            ok = !unlinkat(dir, name, 0);
        }
    }
    closedir(entries);
    return ok;
}

static bool reap_compiler_scratch(const char *path, pid_t group)
{
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return errno == ENOENT;
    struct stat st;
    bool ok = false;
    if (fstat(dir, &st) || st.st_uid != geteuid() || (st.st_mode & 077) ||
        flock(dir, LOCK_EX | LOCK_NB)) goto done;
    if (group < 0) {
        int marker = openat(dir, LATCD_SCRATCH_OWNER,
                            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (marker < 0) goto done;
        LatcdScratchOwner owner;
        struct stat file, ns;
        bool valid = !fstat(marker, &file) && S_ISREG(file.st_mode) &&
            file.st_uid == geteuid() && file.st_size == sizeof(owner) &&
            pread(marker, &owner, sizeof(owner), 0) == sizeof(owner) &&
            owner.group > 1 && !stat("/proc/self/ns/pid", &ns) &&
            ns.st_dev == owner.pidns_dev && ns.st_ino == owner.pidns_ino;
        close(marker);
        if (!valid) goto done;
        group = owner.group;
    }
    /* An exec helper may close inherited fds while still using TMPDIR. */
    if (group > 1 && (!kill(-group, 0) || errno != ESRCH)) goto done;
    if (!remove_scratch_entries(dir, st.st_dev, true)) goto done;
    if (unlinkat(dir, LATCD_SCRATCH_OWNER, 0) && errno != ENOENT) goto done;
    ok = !rmdir(path);
done:
    close(dir);
    return ok;
}

static void sweep_compiler_scratch(void)
{
    const char *root = compiler_scratch_root();
    GDir *dirs = g_dir_open(root, 0, NULL);
    if (!dirs) return;
    const char *name;
    while ((name = g_dir_read_name(dirs))) {
        if (!g_str_has_prefix(name, LATCD_SCRATCH_PREFIX) ||
            strlen(name) != sizeof(LATCD_SCRATCH_PREFIX) - 1 + 6) continue;
        g_autofree char *path = g_build_filename(root, name, NULL);
        (void)reap_compiler_scratch(path, -1);
    }
    g_dir_close(dirs);
}

static int run_compiler(const LatcdConfig *config, uint32_t worker_index,
                        uint32_t compiler_threads, bool competing,
                        LatcdShardSchedule shard_schedule,
                        const char *source, const char *tbset,
                        bool static_tbset, const char *effective_path,
                        const char *requests_path, bool single_static_requests,
                        const char *base_native, const char *base_module,
                        const char *output_native,
                        const char *output, const uint8_t digest[32], const char *prepared_plan,
                        const LatcdSourcePlan *source_plan,
                        LatcdSingleCandidate *candidate,
                        char *error, size_t error_size)
{
    if (validate_toolchain(config, error, error_size)) {
        return -1;
    }
    g_autofree char *deferred_config = (config->deferred_auto || config->deferred_config) ?
        g_build_filename(config->cache_dir, LATCD_DEFERRED_CONFIG, NULL) : NULL;
    if (deferred_config) {
        effective_path = deferred_config;
    }
    int fd = open(source, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return fail(error, error_size, "cannot open compiler input: %s",
                    strerror(errno));
    }
    bool pe = lat_pe_image_has_magic_fd_v2(fd);
    close(fd);
    g_autofree char *pe_target_config = pe && !effective_path ?
        pe_config_path(config, digest) : NULL;
    bool enumerate_only = source_plan && !source_plan->directory;
    if (pe && ((!tbset && !(enumerate_only && effective_path)) || static_tbset ||
               (pe_target_config && access(pe_target_config, R_OK)))) {
        return fail(error, error_size,
                    "PE compilation requires exact keys or configured static discovery");
    }
    const char *arguments[] = {
        config->compiler, "compile-module", source,
        "-o", output, "--runner", config->runner,
        "--runtime-dir", config->runtime_dir, NULL, NULL, NULL, NULL,
    };
    if (tbset) {
        arguments[9] = "--tbset";
        arguments[10] = tbset;
        if (static_tbset) arguments[11] = "--static-tbset";
    }
    const char *enumerate[] = {
        config->compiler, "emit-static-tbset", source, "-o", output,
        "--translation-config", effective_path, NULL,
    };
    const char *plan_batch_size = getenv("LATC_TBPLAN_BATCH_SIZE");
    char sequence_text[32];
    if (source_plan && source_plan->directory) {
        snprintf(sequence_text, sizeof(sequence_text), "%" PRIu64, source_plan->sequence);
    }
    const char *plan_source[] = {
        config->compiler, "plan-source-tbset", source, output,
        source_plan ? source_plan->directory : NULL,
        "--translation-config", effective_path, "--sequence", sequence_text,
        "--batch-size", plan_batch_size ? plan_batch_size : "262144", NULL,
    };
    const char **argv = !source_plan ? arguments :
                        source_plan->directory ? plan_source : enumerate;
    g_autofree char *root = g_canonicalize_filename(compiler_scratch_root(), NULL);
    g_autofree char *scratch = g_build_filename(root, LATCD_SCRATCH_PREFIX "XXXXXX", NULL);
    struct stat pidns;
    if (stat("/proc/self/ns/pid", &pidns) || !g_mkdtemp(scratch)) {
        return fail(error, error_size, "cannot create compiler scratch %s: %s",
                    scratch, strerror(errno));
    }
    int directory = open(scratch, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int lease = directory < 0 ? -1 : fcntl(directory, F_DUPFD_CLOEXEC, 16);
    if (directory >= 0) close(directory);
    if (lease < 0 || flock(lease, LOCK_EX | LOCK_NB)) {
        int saved = errno;
        if (lease >= 0) close(lease);
        rmdir(scratch);
        return fail(error, error_size, "cannot lock compiler scratch %s: %s",
                    scratch, strerror(saved));
    }
    char *library_path = g_strdup_printf("LD_LIBRARY_PATH=%s",
                                         config->runtime_dir);
    char *temporary_path = g_strdup_printf("TMPDIR=%s", scratch);
    char *guest_prefix = config->x86_rootfs ?
        g_strdup_printf("LAT_LD_PREFIX=%s", config->x86_rootfs) : NULL;
    const char *compile_timing = getenv("LATCD_COMPILE_TIMING") ?
        "LATC_COMPILE_TIMING=1" : NULL;
    const char *expand_functions = getenv("LATC_TBSET_EXPAND_FUNCTIONS") ?
        "LATC_TBSET_EXPAND_FUNCTIONS=1" : NULL;
    const char *allow_zero_eflags_stub =
        getenv("LATC_AOT_ALLOW_ZERO_EFLAGS_STUB") ?
        "LATC_AOT_ALLOW_ZERO_EFLAGS_STUB=1" : NULL;
    uint32_t aot_thread_count = compiler_thread_count(config, tbset);
    if (compiler_threads) {
        aot_thread_count = compiler_threads;
    }
    char *aot_threads = g_strdup_printf("LATC_AOT_THREADS=%u",
                                         aot_thread_count);
    char *native_base = base_native ?
        g_strdup_printf("LATC_NATIVE_BASE=%s", base_native) : NULL;
    char *module_base = base_module ?
        g_strdup_printf("LATC_NATIVE_BASE_MODULE=%s", base_module) : NULL;
    char *native_output = output_native ?
        g_strdup_printf("LATC_NATIVE_OUTPUT=%s", output_native) : NULL;
    char digest_text[65];
    digest_hex(digest, digest_text);
    uint64_t measured_tbset_keys = getenv("LATCD_COMPILE_TIMING") ?
        tbset_record_count(tbset, digest) : UINT64_MAX;
    int64_t tbset_keys = measured_tbset_keys == UINT64_MAX ? -1 :
        (int64_t)measured_tbset_keys;
    char *trusted_digest = g_strdup_printf("LATC_TRUSTED_SOURCE_BLAKE3_256=%s",
                                            digest_text);
    const char *closure_limit = getenv("LATC_TBSET_CLOSURE_LIMIT");
    if (!closure_limit || !*closure_limit) {
        closure_limit = "20000";
    }
    char *closure_environment = g_strdup_printf(
        "LATC_TBSET_CLOSURE_LIMIT=%s", closure_limit);
    const char *selection = deferred_config ? "exact" :
                          pe ? (single_static_requests ? "exact-static" : "exact") :
                                 getenv("LATC_TBSET_SELECTION");
    char *selection_environment = g_strdup_printf("LATC_TBSET_SELECTION=%s",
        selection && *selection ? selection : "bounded");
    g_autofree char *pe_config_environment = pe_target_config ?
        g_strdup_printf("LATC_PE_TARGET_CONFIG=%s", pe_target_config) : NULL;
    const char *script_dir = getenv("LATC_SCRIPT_DIR");
    g_autofree char *script_dir_environment = script_dir && *script_dir ?
        g_strdup_printf("LATC_SCRIPT_DIR=%s", script_dir) : NULL;
    const char *disable_local_dispatch =
        getenv("LATC_DISABLE_LOCAL_DISPATCH");
    g_autofree char *plan_batch_size_environment = plan_batch_size ?
        g_strdup_printf("LATC_TBPLAN_BATCH_SIZE=%s", plan_batch_size) : NULL;
    const char *reuse_stage1 = getenv("LATC_REUSE_STAGE1_BUNDLE");
    char *reuse_stage1_environment = reuse_stage1 ?
        g_strdup_printf("LATC_REUSE_STAGE1_BUNDLE=%s", reuse_stage1) : NULL;
    const char *stage1_mode = getenv("LATC_STAGE1_CFG_MODE");
    if (!stage1_mode || !*stage1_mode) stage1_mode = "ranges";
    char *stage1_mode_environment = g_strdup_printf(
        "LATC_STAGE1_CFG_MODE=%s", stage1_mode);
    const char *write_cfg = pe ? NULL : source_plan && source_plan->directory ? "1" :
                            getenv("LATC_WRITE_PLAN_CFG");
    g_autofree char *write_cfg_environment = write_cfg ?
        g_strdup_printf("LATC_WRITE_PLAN_CFG=%s", write_cfg) : NULL;
    const char *reuse_cfg = pe ? NULL : getenv("LATC_REUSE_PLAN_CFG");
    g_autofree char *reuse_cfg_environment = reuse_cfg ?
        g_strdup_printf("LATC_REUSE_PLAN_CFG=%s", reuse_cfg) : NULL;
    const char *sealed_stage1 = getenv("LATCD_EXPERIMENT_SEALED_STAGE1");
    g_autofree char *sealed_stage1_environment = sealed_stage1 ?
        g_strdup_printf("LATC_EXPERIMENT_SEALED_STAGE1=%s", sealed_stage1) : NULL;
    g_autofree char *effective_environment = effective_path ?
        g_strdup_printf("LATC_SINGLE_GEN_CONFIG_VERIFY=%s", effective_path) : NULL;
    g_autofree char *requests_environment = requests_path ?
        g_strdup_printf("LATC_SINGLE_GEN_PUBLISH_REQUESTS=%s", requests_path) : NULL;
    g_autofree char *plan_environment = prepared_plan ?
        g_strdup_printf("LATC_OFFLINE_PREPARED_PLAN=%s", prepared_plan) : NULL;
    const char *direct_pack = getenv("LATCD_SINGLE_GEN_DIRECT_PACK");
    g_autofree char *direct_pack_environment = effective_path && requests_path &&
        !base_native && !base_module && !output_native && direct_pack ?
        g_strdup_printf("LATC_SINGLE_GEN_DIRECT_PACK=%s", direct_pack) : NULL;
    const char *shard_memory = getenv("LATCD_NATIVE_SHARD_MEMORY");
    const char *link_memory = getenv("LATCD_RAM_LINK_OBJECT");
    bool defer_compiler_memory = shard_schedule == LATCD_SHARDS_DEFER_MEMORY;
    bool ram_link_object = !defer_compiler_memory &&
        single_static_requests && effective_path && requests_path &&
        !base_native && !base_module && !output_native &&
        (!link_memory || !strcmp(link_memory, "1"));
    int handoff[2] = {-1, -1};
    char handoff_environment[64];
    if (candidate && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff) == 0) {
        snprintf(handoff_environment, sizeof(handoff_environment),
                 "LATC_SINGLE_CANDIDATE_SOCKET=%d", handoff[1]);
    }
    const char *environment[40];
    size_t environment_count = 0;
    environment[environment_count++] = "PATH=/usr/bin:/bin";
    environment[environment_count++] = "LANG=C";
    environment[environment_count++] = "LC_ALL=C";
    environment[environment_count++] = library_path;
    environment[environment_count++] = temporary_path;
    environment[environment_count++] = aot_threads;
    environment[environment_count++] = trusted_digest;
    if (guest_prefix) environment[environment_count++] = guest_prefix;
    if (native_base) environment[environment_count++] = native_base;
    if (module_base) environment[environment_count++] = module_base;
    if (native_output) environment[environment_count++] = native_output;
    if (compile_timing) environment[environment_count++] = compile_timing;
    if (expand_functions) environment[environment_count++] = expand_functions;
    if (allow_zero_eflags_stub) {
        environment[environment_count++] = allow_zero_eflags_stub;
    }
    environment[environment_count++] = closure_environment;
    environment[environment_count++] = selection_environment;
    if (config->exact_pack_ranges && tbset && !pe && !static_tbset &&
        !base_native && !base_module) {
        environment[environment_count++] = "LATC_EXACT_PACK_RANGES=1";
    }
    if (pe_config_environment) {
        environment[environment_count++] = pe_config_environment;
    }
    if (script_dir_environment) {
        environment[environment_count++] = script_dir_environment;
    }
    if (disable_local_dispatch && *disable_local_dispatch) {
        environment[environment_count++] = "LATC_DISABLE_LOCAL_DISPATCH=1";
    }
    if (plan_batch_size_environment) {
        environment[environment_count++] = plan_batch_size_environment;
    }
    if (reuse_stage1_environment) {
        environment[environment_count++] = reuse_stage1_environment;
    }
    environment[environment_count++] = stage1_mode_environment;
    if (write_cfg_environment) environment[environment_count++] = write_cfg_environment;
    if (reuse_cfg_environment) environment[environment_count++] = reuse_cfg_environment;
    if (sealed_stage1_environment) {
        environment[environment_count++] = sealed_stage1_environment;
    }
    if (effective_environment) environment[environment_count++] = effective_environment;
    if (requests_environment) environment[environment_count++] = requests_environment;
    if (single_static_requests) environment[environment_count++] = "LATC_SINGLE_GEN_STATIC_REQUESTS=1";
    if (shard_schedule == LATCD_SHARDS_ORDERED) {
        environment[environment_count++] = "LATC_SHARD_SCHEDULE=ordered";
    } else if (shard_schedule == LATCD_SHARDS_OVERLAP) {
        environment[environment_count++] = "LATC_SHARD_SCHEDULE=overlap";
        if (config->flush_only && prepared_plan && single_static_requests) {
            if (!g_strcmp0(getenv("LATCD_OFFLINE_SHARD_WORKER_PREFETCH"), "1")) {
                environment[environment_count++] = "LATC_SHARD_WORKER_PREFETCH=1";
            }
            if (!g_strcmp0(getenv("LATCD_OFFLINE_STAGE1_OVERLAP"), "1")) {
                environment[environment_count++] = "LATC_OFFLINE_STAGE1_OVERLAP=1";
            }
        }
    }
    if (plan_environment) environment[environment_count++] = plan_environment;
    if (direct_pack_environment) environment[environment_count++] = direct_pack_environment;
    if (defer_compiler_memory || (shard_memory && !strcmp(shard_memory, "0"))) {
        environment[environment_count++] = "LATC_NATIVE_SHARD_MEMORY=0";
    }
    if (ram_link_object) environment[environment_count++] = "LATC_RAM_LINK_OBJECT=1";
    environment[environment_count++] = "LATC_SKIP_FINAL_INSPECT=1";
    if (handoff[1] >= 0) environment[environment_count++] = handoff_environment;
    environment[environment_count] = NULL;
    int64_t compiler_started = g_get_monotonic_time();
    pid_t child = fork();
    int fork_error = child < 0 ? errno : 0;
    if (child == 0) {
        if (setpgid(0, 0)) {
            _exit(126);
        }
        LatcdScratchOwner owner = { pidns.st_dev, pidns.st_ino, getpid() };
        int marker = openat(lease, LATCD_SCRATCH_OWNER,
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (marker < 0 || write(marker, &owner, sizeof(owner)) != sizeof(owner) ||
            close(marker) || fcntl(lease, F_SETFD, 0)) {
            _exit(126);
        }
        if (competing) {
            errno = 0;
            if (nice(LATCD_COMPETING_NICE) == -1 && errno) _exit(126);
#ifdef SYS_ioprio_set
            /* Class 1 is process I/O; class 3 is idle best-effort I/O. */
            (void)syscall(SYS_ioprio_set, 1, 0, 3u << 13);
#endif
        }
        compiler_limits(config);
        if (handoff[1] >= 0) (void)fcntl(handoff[1], F_SETFD, 0);
        execve(config->compiler, (char *const *)argv, (char *const *)environment);
        _exit(127);
    }
    if (handoff[1] >= 0) close(handoff[1]);
    close(lease);
    if (child < 0) {
        if (handoff[0] >= 0) close(handoff[0]);
        (void)reap_compiler_scratch(scratch, 0);
        g_free(library_path);
        g_free(temporary_path);
        g_free(guest_prefix);
        g_free(aot_threads);
        g_free(native_base);
        g_free(module_base);
        g_free(native_output);
        g_free(trusted_digest);
        g_free(closure_environment);
        g_free(selection_environment);
        g_free(reuse_stage1_environment);
        g_free(stage1_mode_environment);
        return fail(error, error_size, "cannot start compiler: %s",
                    strerror(fork_error));
    }
    setpgid(child, child);
    compiler_process_groups[worker_index] = child;
    if (stop_requested) {
        kill(-child, SIGTERM);
    }
    int status = 0;
    pid_t waited = 0;
    struct rusage usage = {0};
    if (handoff[0] >= 0) {
        struct pollfd ready = {.fd = handoff[0], .events = POLLIN};
        /* A compiler may exit before sending, even with live descendants. */
        while (!waited) {
            int result = poll(&ready, 1, 50);
            if (result) break;
            do {
                waited = wait4(child, &status, WNOHANG, &usage);
            } while (waited < 0 && errno == EINTR);
        }
        if (waited >= 0) inspect_compiler_candidate(handoff[0], output, candidate);
        close(handoff[0]);
    }
    if (!waited) {
        do {
            waited = wait4(child, &status, 0, &usage);
        } while (waited < 0 && errno == EINTR);
    }
    /*
     * Compiler shell scripts can exit after SIGTERM while a grandchild keeps
     * translating in the compiler's process group.  Do not lose the PGID
     * when the leader is reaped: terminate any remaining descendants before
     * marking this worker idle.
     */
    int wait_error = waited < 0 ? errno : 0;
    if (!kill(-child, 0) || errno == EPERM) {
        struct timespec grace = { .tv_nsec = 100 * 1000 * 1000 };
        kill(-child, SIGTERM);
        nanosleep(&grace, NULL);
        kill(-child, SIGKILL);
        for (unsigned i = 0; i < 25; i++) {
            if (kill(-child, 0) && errno == ESRCH) break;
            g_usleep(10000);
        }
    }
    compiler_process_groups[worker_index] = 0;
    if (!reap_compiler_scratch(scratch, child)) {
        fprintf(stderr, "latcd: deferred compiler scratch cleanup: %s\n", scratch);
    }
    g_free(library_path);
    g_free(temporary_path);
    g_free(guest_prefix);
    g_free(aot_threads);
    g_free(native_base);
    g_free(module_base);
    g_free(native_output);
    g_free(trusted_digest);
    g_free(closure_environment);
    g_free(selection_environment);
    g_free(reuse_stage1_environment);
    g_free(stage1_mode_environment);
    if (waited < 0) {
        return fail(error, error_size, "cannot wait for compiler: %s",
                    strerror(wait_error));
    }
    if (compile_timing) {
        bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
        const char *mode = source_plan ?
            (source_plan->directory ? "static-plan" : "static-discovery") : static_tbset ? "static" :
            (base_native || base_module ? "incremental" : "initial");
        fprintf(stderr,
                "latcd: timing compiler source=%s mode=%s status=%s "
                "wall_ms=%" PRIi64 " maxrss_kib=%ld keys=%" PRIi64
                " threads=%u stage1_cfg_mode=%s write_plan_cfg=%s reuse_plan_cfg=%s"
                " user_ms=%" PRIi64 " sys_ms=%" PRIi64
                " inblock=%ld oublock=%ld\n",
                digest_text, mode, ok ? "ok" : "failed",
                (g_get_monotonic_time() - compiler_started) / 1000,
                usage.ru_maxrss, tbset_keys, aot_thread_count, stage1_mode,
                write_cfg && *write_cfg ? write_cfg : "default",
                reuse_cfg && *reuse_cfg ? reuse_cfg : "default",
                (int64_t)usage.ru_utime.tv_sec * 1000 + usage.ru_utime.tv_usec / 1000,
                (int64_t)usage.ru_stime.tv_sec * 1000 + usage.ru_stime.tv_usec / 1000,
                usage.ru_inblock, usage.ru_oublock);
    }
    if (!WIFEXITED(status)) {
        return fail(error, error_size, "compiler terminated by signal");
    }
    if (WEXITSTATUS(status)) {
        return fail(error, error_size, "compiler failed with exit status %d",
                    WEXITSTATUS(status));
    }
    return 0;
}

static int sync_file(const char *path, char *error, size_t error_size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 || fsync(fd)) {
        int saved = errno;
        if (fd >= 0) {
            close(fd);
        }
        return fail(error, error_size, "cannot sync module: %s",
                    strerror(saved));
    }
    close(fd);
    return 0;
}

static int open_cached_file(const char *source, uint64_t max_size,
                             char *error, size_t error_size)
{
    int input = open(source, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat status;
    if (input < 0 || fstat(input, &status) || !S_ISREG(status.st_mode) ||
        status.st_uid != geteuid() || status.st_nlink != 1 ||
        (status.st_mode & 0222) || status.st_size <= 0 ||
        (uint64_t)status.st_size > max_size) {
        int saved = errno;
        if (input >= 0) close(input);
        errno = saved ? saved : ENOEXEC;
        return fail(error, error_size,
                    "cannot open canonical native image: %s",
                    strerror(errno));
    }
    return input;
}

static int snapshot_cached_fd(int input, const char *temporary_dir,
                              char **snapshot, char *error, size_t error_size)
{
    *snapshot = NULL;
    struct stat before, after;
    if (fstat(input, &before)) {
        return fail(error, error_size, "cannot inspect pinned cache file");
    }
    char *path = g_build_filename(temporary_dir, "base-native-XXXXXX", NULL);
    int output = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    if (output < 0) {
        g_free(path);
        return fail(error, error_size,
                    "cannot create canonical native snapshot: %s",
                    strerror(errno));
    }
    unsigned char buffer[128 * 1024];
    int result = 0;
    off_t position = 0;
    while (position < before.st_size) {
        size_t wanted = MIN(sizeof(buffer), (uint64_t)(before.st_size - position));
        ssize_t count = pread(input, buffer, wanted, position);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            result = fail(error, error_size,
                          "cannot read canonical native image: %s",
                          strerror(errno));
            break;
        }
        if (!count) {
            result = fail(error, error_size, "pinned cache file was truncated");
            break;
        }
        position += count;
        ssize_t offset = 0;
        while (offset < count) {
            ssize_t written = write(output, buffer + offset, count - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) {
                result = fail(error, error_size,
                              "cannot write canonical native snapshot: %s",
                              strerror(errno));
                break;
            }
            offset += written;
        }
        if (result) break;
    }
    /* Rename/unlink can change ctime/link count without changing pinned bytes. */
    if (!result && (fstat(input, &after) ||
        before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
        before.st_size != after.st_size || before.st_mode != after.st_mode ||
        before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec)) {
        result = fail(error, error_size,
                      "pinned cache file changed while copying");
    }
    if (close(output) && !result) {
        result = fail(error, error_size,
                      "cannot close canonical native snapshot: %s",
                      strerror(errno));
    }
    if (result) {
        unlink(path);
        g_free(path);
        return -1;
    }
    *snapshot = path;
    return 0;
}

static int snapshot_cached_file(const char *source, const char *temporary_dir,
                                uint64_t max_size, char **snapshot,
                                char *error, size_t error_size)
{
    *snapshot = NULL;
    int input = open_cached_file(source, max_size, error, error_size);
    if (input < 0) return -1;
    /* Caller holds cache_lock; the descriptor survives retirement/eviction. */
    pthread_mutex_unlock(&cache_lock);
    int result = snapshot_cached_fd(input, temporary_dir, snapshot,
                                    error, error_size);
    close(input);
    pthread_mutex_lock(&cache_lock);
    return result;
}

static char *cached_fd_digest(int fd)
{
    struct stat status;
    if (fd < 0) return NULL;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_uid != geteuid() || (status.st_mode & 0222) ||
        status.st_size <= 0) {
        return NULL;
    }
    LatFileDigest *checksum = lat_file_digest_new();
    unsigned char buffer[128 * 1024];
    bool failed = false;
    off_t offset = 0;
    while (offset < status.st_size) {
        size_t wanted = MIN(sizeof(buffer), (uint64_t)(status.st_size - offset));
        ssize_t count = pread(fd, buffer, wanted, offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { failed = true; break; }
        if (!count) { failed = true; break; }
        lat_file_digest_update(checksum, buffer, count);
        offset += count;
    }
    struct stat after;
    if (fstat(fd, &after) || !metadata_equal(&status, &after) ||
        status.st_mode != after.st_mode) failed = true;
    char *digest = failed ? NULL : g_strdup(lat_file_digest_get_hex(checksum));
    lat_file_digest_free(checksum);
    return digest;
}

static char *cached_file_digest(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    char *digest = cached_fd_digest(fd);
    if (fd >= 0 && close(fd)) g_clear_pointer(&digest, g_free);
    return digest;
}

static int write_fd_all(int fd, const void *data, size_t size,
                        char *error, size_t error_size)
{
    const uint8_t *bytes = data;
    size_t position = 0;
    while (position < size) {
        ssize_t written = write(fd, bytes + position, size - position);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            return fail(error, error_size, "cannot write file: %s",
                        strerror(written < 0 ? errno : EIO));
        }
        position += written;
    }
    return 0;
}

static const char *native_storage_name(LatcdNativeStorage storage)
{
    return storage == LATCD_NATIVE_STORAGE_ZSTD ? "zstd" : "raw";
}

static LatcdNativeStorage native_storage_from_name(const char *name)
{
    return name && g_str_has_suffix(name, LATCD_NATIVE_ZSTD_SUFFIX) ?
        LATCD_NATIVE_STORAGE_ZSTD : LATCD_NATIVE_STORAGE_RAW;
}

static int native_zstd_header_read(int fd, LatcdNativeZstdHeader *header,
                                   char *error, size_t error_size)
{
    static const uint8_t zeroes[sizeof(header->reserved)] = {0};
    if (pread(fd, header, sizeof(*header), 0) != sizeof(*header) ||
        memcmp(header->magic, LATCD_NATIVE_ZSTD_MAGIC,
               sizeof(header->magic)) ||
        header->version != LATCD_NATIVE_ZSTD_VERSION ||
        header->header_size != sizeof(*header) || !header->raw_size ||
        memcmp(header->reserved, zeroes, sizeof(zeroes))) {
        return fail(error, error_size, "invalid compressed native header");
    }
    return 0;
}

static int native_identity_from_fd(int fd, const char *name,
                                   LatcdNativeIdentity *identity,
                                   char *error, size_t error_size)
{
    struct stat status;
    memset(identity, 0, sizeof(*identity));
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_uid != geteuid() || status.st_nlink != 1 ||
        (status.st_mode & 0222) || status.st_size <= 0) {
        return fail(error, error_size,
                    "cannot inspect canonical native image: %s",
                    strerror(errno ? errno : ENOEXEC));
    }
    char *file_sha256 = cached_fd_digest(fd);
    if (!file_sha256) {
        return fail(error, error_size, "cannot hash canonical native image");
    }
    g_strlcpy(identity->file_sha256, file_sha256,
              sizeof(identity->file_sha256));
    g_free(file_sha256);
    identity->file_size = status.st_size;
    identity->storage = native_storage_from_name(name);
    if (identity->storage == LATCD_NATIVE_STORAGE_ZSTD) {
        LatcdNativeZstdHeader header;
        if (native_zstd_header_read(fd, &header, error, error_size)) return -1;
        digest_hex(header.raw_sha256, identity->raw_sha256);
        identity->raw_size = header.raw_size;
    } else {
        g_strlcpy(identity->raw_sha256, identity->file_sha256,
                  sizeof(identity->raw_sha256));
        identity->raw_size = status.st_size;
    }
    return 0;
}

static int native_manifest_valid(const LatcdConfig *config,
                                 const LatcdCurrentManifest *manifest,
                                 char *error, size_t error_size)
{
    char *path = g_build_filename(config->cache_dir, manifest->native, NULL);
    int fd = open_cached_file(path, UINT64_MAX, error, error_size);
    g_free(path);
    if (fd < 0) return -1;
    LatcdNativeIdentity identity;
    int result = native_identity_from_fd(fd, manifest->native, &identity,
                                         error, error_size);
    close(fd);
    if (result) return -1;
    if (identity.storage != manifest->native_storage ||
        !manifest->native_sha256 ||
        strcmp(identity.raw_sha256, manifest->native_sha256) ||
        (manifest->native_size &&
         identity.raw_size != manifest->native_size) ||
        (manifest->native_file_sha256 &&
         strcmp(identity.file_sha256, manifest->native_file_sha256)) ||
        (manifest->native_file_size &&
         identity.file_size != manifest->native_file_size)) {
        return fail(error, error_size, "current native identity mismatch");
    }
    return 0;
}

static int compress_native_fd(int input, uint64_t max_raw_size,
                              const char *temporary_dir, char **compressed,
                              LatcdNativeIdentity *identity,
                              char *error, size_t error_size)
{
    struct stat before, after;
    *compressed = NULL;
    memset(identity, 0, sizeof(*identity));
    if (fstat(input, &before) || !S_ISREG(before.st_mode) ||
        before.st_uid != geteuid() || before.st_nlink != 1 ||
        (before.st_mode & 0222) || before.st_size <= 0 ||
        (uint64_t)before.st_size > max_raw_size) {
        return fail(error, error_size, "invalid raw native input: %s",
                    strerror(errno ? errno : ENOEXEC));
    }
    char *path = g_build_filename(temporary_dir, "native-zstd-XXXXXX", NULL);
    int output = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    if (output < 0) {
        g_free(path);
        return fail(error, error_size, "cannot create compressed native: %s",
                    strerror(errno));
    }
    LatcdNativeZstdHeader placeholder = {0};
    int result = write_fd_all(output, &placeholder, sizeof(placeholder),
                              error, error_size);
    ZSTD_CCtx *zstd = ZSTD_createCCtx();
    LatFileDigest *raw_checksum = lat_file_digest_new();
    if (result || !zstd || !raw_checksum) {
        if (!result) result = fail(error, error_size,
                                   "cannot initialize zstd compression");
        goto out;
    }
    size_t parameter = ZSTD_CCtx_setParameter(zstd, ZSTD_c_compressionLevel,
                                               LATCD_NATIVE_ZSTD_LEVEL);
    if (ZSTD_isError(parameter)) {
        result = fail(error, error_size, "cannot set zstd compression level: %s",
                      ZSTD_getErrorName(parameter));
        goto out;
    }
    parameter = ZSTD_CCtx_setParameter(zstd, ZSTD_c_checksumFlag, 1);
    if (ZSTD_isError(parameter)) {
        result = fail(error, error_size, "cannot enable zstd checksum: %s",
                      ZSTD_getErrorName(parameter));
        goto out;
    }
    parameter = ZSTD_CCtx_setParameter(zstd, ZSTD_c_nbWorkers,
                                        LATCD_NATIVE_ZSTD_THREADS);
    if (ZSTD_isError(parameter)) {
        parameter = ZSTD_CCtx_setParameter(zstd, ZSTD_c_nbWorkers, 0);
        if (ZSTD_isError(parameter)) {
            result = fail(error, error_size,
                          "cannot configure zstd compression workers: %s",
                          ZSTD_getErrorName(parameter));
            goto out;
        }
    }
    size_t input_capacity = 128 * 1024;
    size_t output_capacity = ZSTD_CStreamOutSize();
    uint8_t *input_buffer = g_malloc(input_capacity);
    uint8_t *output_buffer = g_malloc(output_capacity);
    off_t position = 0;
    while (position < before.st_size) {
        size_t wanted = MIN(input_capacity, (uint64_t)(before.st_size - position));
        ssize_t count = pread(input, input_buffer, wanted, position);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            result = fail(error, error_size, "cannot read raw native input: %s",
                          strerror(count < 0 ? errno : EIO));
            break;
        }
        position += count;
        lat_file_digest_update(raw_checksum, input_buffer, count);
        ZSTD_inBuffer source = {.src = input_buffer, .size = count};
        while (source.pos < source.size) {
            ZSTD_outBuffer target = {.dst = output_buffer,
                                     .size = output_capacity};
            size_t zresult = ZSTD_compressStream2(zstd, &target, &source,
                                                  ZSTD_e_continue);
            if (ZSTD_isError(zresult)) {
                result = fail(error, error_size, "zstd compression failed: %s",
                              ZSTD_getErrorName(zresult));
                break;
            }
            if (target.pos && (result = write_fd_all(output, output_buffer,
                    target.pos, error, error_size))) {
                break;
            }
        }
        if (result) break;
    }
    size_t remaining = 1;
    ZSTD_inBuffer finish = {0};
    while (!result && remaining) {
        ZSTD_outBuffer target = {.dst = output_buffer, .size = output_capacity};
        remaining = ZSTD_compressStream2(zstd, &target, &finish, ZSTD_e_end);
        if (ZSTD_isError(remaining)) {
            result = fail(error, error_size,
                          "zstd compression finalization failed: %s",
                          ZSTD_getErrorName(remaining));
            break;
        }
        if (target.pos && (result = write_fd_all(output, output_buffer,
                target.pos, error, error_size))) {
            break;
        }
    }
    g_free(output_buffer);
    g_free(input_buffer);
    if (result) goto out;
    if (position != before.st_size) {
        result = fail(error, error_size, "raw native input was truncated");
        goto out;
    }
    LatcdNativeZstdHeader header = {0};
    memcpy(header.magic, LATCD_NATIVE_ZSTD_MAGIC, sizeof(header.magic));
    header.version = LATCD_NATIVE_ZSTD_VERSION;
    header.header_size = sizeof(header);
    header.raw_size = before.st_size;
    const char *raw_hex = lat_file_digest_get_hex(raw_checksum);
    for (size_t i = 0; i < 32; i++) {
        int high = g_ascii_xdigit_value(raw_hex[i * 2]);
        int low = g_ascii_xdigit_value(raw_hex[i * 2 + 1]);
        header.raw_sha256[i] = (high << 4) | low;
    }
    if (pwrite(output, &header, sizeof(header), 0) != sizeof(header)) {
        result = fail(error, error_size, "cannot finalize compressed native: %s",
                      strerror(errno));
        goto out;
    }
    if (fchmod(output, 0444) || fsync(output)) {
        result = fail(error, error_size, "cannot protect compressed native: %s",
                      strerror(errno));
        goto out;
    }
    if (fstat(input, &after) ||
        before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
        before.st_size != after.st_size || before.st_mode != after.st_mode ||
        before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec) {
        result = fail(error, error_size, "raw native input changed while compressing");
        goto out;
    }
    if (close(output)) {
        output = -1;
        result = fail(error, error_size, "cannot close compressed native: %s",
                      strerror(errno));
        goto out;
    }
    output = -1;
    char *file_sha256 = cached_file_digest(path);
    struct stat status;
    if (!file_sha256 || lstat(path, &status) || !S_ISREG(status.st_mode)) {
        g_free(file_sha256);
        result = fail(error, error_size, "cannot inspect compressed native");
        goto out;
    }
    identity->storage = LATCD_NATIVE_STORAGE_ZSTD;
    g_strlcpy(identity->raw_sha256, raw_hex,
              sizeof(identity->raw_sha256));
    g_strlcpy(identity->file_sha256, file_sha256,
              sizeof(identity->file_sha256));
    identity->raw_size = before.st_size;
    identity->file_size = status.st_size;
    g_free(file_sha256);
    *compressed = path;
    path = NULL;
out:
    if (raw_checksum) lat_file_digest_free(raw_checksum);
    if (zstd) ZSTD_freeCCtx(zstd);
    if (output >= 0) close(output);
    if (path) {
        unlink(path);
        g_free(path);
    }
    return result;
}

static int snapshot_zstd_native_fd(int input, uint64_t expected_size,
                                   const char *expected_sha256,
                                   uint64_t max_size, const char *temporary_dir,
                                   char **snapshot, char *error, size_t error_size)
{
    struct stat before, after;
    *snapshot = NULL;
    LatcdNativeZstdHeader header;
    if (!expected_size || expected_size > max_size) {
        return fail(error, error_size, "invalid expected native size");
    }
    if (native_zstd_header_read(input, &header, error, error_size) ||
        header.raw_size != expected_size || fstat(input, &before)) {
        return -1;
    }
    char *path = g_build_filename(temporary_dir, "base-native-XXXXXX", NULL);
    int output = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    ZSTD_DCtx *zstd = ZSTD_createDCtx();
    LatFileDigest *checksum = lat_file_digest_new();
    int result = output < 0 || !zstd || !checksum;
    if (result) fail(error, error_size, "cannot initialize zstd decompression");
    size_t input_capacity = ZSTD_DStreamInSize();
    size_t output_capacity = ZSTD_DStreamOutSize();
    uint8_t *input_buffer = result ? NULL : g_malloc(input_capacity);
    uint8_t *output_buffer = result ? NULL : g_malloc(output_capacity);
    if (!result && (!input_buffer || !output_buffer)) {
        result = fail(error, error_size,
                      "cannot allocate zstd decompression buffers");
    }
    off_t position = sizeof(header);
    uint64_t raw_size = 0;
    bool frame_done = false;
    while (!result && position < before.st_size) {
        size_t wanted = MIN(input_capacity,
                            (uint64_t)(before.st_size - position));
        ssize_t count = pread(input, input_buffer, wanted, position);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            result = fail(error, error_size,
                          "cannot read compressed native: %s",
                          strerror(count < 0 ? errno : EIO));
            break;
        }
        position += count;
        if (frame_done) {
            result = fail(error, error_size,
                          "compressed native has trailing data");
            break;
        }
        ZSTD_inBuffer source = {.src = input_buffer, .size = count};
        while (source.pos < source.size) {
            ZSTD_outBuffer target = {.dst = output_buffer,
                                     .size = output_capacity};
            size_t zresult = ZSTD_decompressStream(zstd, &target, &source);
            if (ZSTD_isError(zresult)) {
                result = fail(error, error_size,
                              "zstd decompression failed: %s",
                              ZSTD_getErrorName(zresult));
                break;
            }
            if (zresult == 0) frame_done = true;
            if (target.pos) {
                if (target.pos > expected_size ||
                    raw_size > expected_size - target.pos) {
                    result = fail(error, error_size,
                                  "compressed native exceeds expected size");
                    break;
                }
                lat_file_digest_update(checksum, output_buffer, target.pos);
                raw_size += target.pos;
                if ((result = write_fd_all(output, output_buffer,
                        target.pos, error, error_size))) {
                    break;
                }
            }
            if (frame_done && source.pos != source.size) {
                result = fail(error, error_size,
                              "compressed native has trailing data");
                break;
            }
        }
    }
    if (!result && !frame_done) {
        result = fail(error, error_size, "compressed native is truncated");
    }
    if (!result && raw_size != expected_size) {
        result = fail(error, error_size,
                      "compressed native size does not match manifest");
    }
    char raw_hex[65] = {0}, header_hex[65] = {0};
    if (!result) {
        g_strlcpy(raw_hex, lat_file_digest_get_hex(checksum), sizeof(raw_hex));
        digest_hex(header.raw_sha256, header_hex);
        if (strcmp(raw_hex, header_hex)) {
            result = fail(error, error_size,
                          "compressed native digest does not match header");
        } else if (!expected_sha256 || strlen(expected_sha256) != 64 ||
                   strcmp(raw_hex, expected_sha256)) {
            result = fail(error, error_size,
                          "compressed native digest does not match manifest");
        }
    }
    if (!result && (fchmod(output, 0400) ||
        fstat(input, &after) ||
        before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
        before.st_size != after.st_size || before.st_mode != after.st_mode ||
        before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec)) {
        result = fail(error, error_size,
                      "compressed native changed while decompressing");
    }
    if (output >= 0 && close(output) && !result) {
        result = fail(error, error_size,
                      "cannot close canonical native snapshot: %s",
                      strerror(errno));
    }
    g_free(output_buffer);
    g_free(input_buffer);
    if (checksum) lat_file_digest_free(checksum);
    if (zstd) ZSTD_freeDCtx(zstd);
    if (result) {
        unlink(path);
        g_free(path);
    } else {
        *snapshot = path;
    }
    return result;
}

static int snapshot_current_pair(const LatcdConfig *config,
                                 const LatcdCurrentManifest *manifest,
                                 const uint8_t digest[32], const char *temporary,
                                 char **native, char **module,
                                 char *error, size_t error_size)
{
    /* Caller holds cache_lock. Old manifests have no proof for plan dedup. */
    if (!manifest->module_sha256 && !manifest->native_sha256) return 0;
    if (!manifest->module_sha256 || !manifest->native_sha256) {
        return fail(error, error_size, "incomplete module/native pair digests");
    }
    if (strlen(manifest->module_sha256) != 64 ||
        strlen(manifest->native_sha256) != 64) {
        return fail(error, error_size, "invalid module/native pair digests");
    }
    char *module_path = g_build_filename(config->cache_dir, manifest->module, NULL);
    char *native_path = g_build_filename(config->cache_dir, manifest->native, NULL);
    int native_fd = open_cached_file(native_path, config->file_size_limit,
                                     error, error_size);
    int module_fd = native_fd >= 0 ? open_cached_file(
        module_path, config->file_size_limit, error, error_size) : -1;
    g_free(module_path);
    g_free(native_path);
    if (module_fd < 0) {
        if (native_fd >= 0) close(native_fd);
        return -1;
    }
    /* Pin both members of one selected generation before releasing the lock. */
    pthread_mutex_unlock(&cache_lock);
    int result = 0;
    if (manifest->native_storage == LATCD_NATIVE_STORAGE_ZSTD) {
        char *file_sha = cached_fd_digest(native_fd);
        if (!file_sha || !manifest->native_file_sha256 ||
            strlen(manifest->native_file_sha256) != 64 ||
            strcmp(file_sha, manifest->native_file_sha256)) {
            result = fail(error, error_size,
                          "compressed native file digest mismatch");
        } else {
            result = snapshot_zstd_native_fd(native_fd, manifest->native_size,
                manifest->native_sha256, config->file_size_limit, temporary,
                native, error, error_size);
        }
        g_free(file_sha);
    } else {
        result = snapshot_cached_fd(native_fd, temporary, native,
                                    error, error_size);
    }
    if (!result) result = snapshot_cached_fd(module_fd, temporary, module,
                                             error, error_size);
    close(native_fd);
    close(module_fd);
    if (!result && (chmod(*native, 0400) || chmod(*module, 0400))) {
        result = fail(error, error_size, "cannot protect module/native snapshots");
    }
    char *module_sha = !result ? cached_file_digest(*module) : NULL;
    char *native_sha = !result &&
        manifest->native_storage == LATCD_NATIVE_STORAGE_RAW ?
        cached_file_digest(*native) : NULL;
    LatAotModuleInfoV2 info;
    bool raw_native_valid = manifest->native_storage != LATCD_NATIVE_STORAGE_RAW ||
        (native_sha && !strcmp(native_sha, manifest->native_sha256));
    if (!result && (!module_sha ||
        strcmp(module_sha, manifest->module_sha256))) {
        result = fail(error, error_size, "module/native pair snapshot mismatch: module digest");
    } else if (!result && !raw_native_valid) {
        result = fail(error, error_size, "module/native pair snapshot mismatch: raw native digest");
    } else if (!result && !cached_module_inspect(*module, digest, &info)) {
        result = fail(error, error_size, "module/native pair snapshot mismatch: module inspection");
    }
    g_free(module_sha);
    g_free(native_sha);
    pthread_mutex_lock(&cache_lock);
    if (result) {
        if (*native) unlink(*native);
        if (*module) unlink(*module);
        g_clear_pointer(native, g_free);
        g_clear_pointer(module, g_free);
    }
    return result;
}

static int sync_directory(const char *path, char *error, size_t error_size)
{
    int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0 || fsync(directory)) {
        int saved = errno;
        if (directory >= 0) {
            close(directory);
        }
        return fail(error, error_size, "cannot sync cache directory: %s",
                    strerror(saved));
    }
    close(directory);
    return 0;
}

static int owned_module_inspect(const char *path, LatAotModuleInfoV2 *info)
{
    struct stat status;
    return !lstat(path, &status) && S_ISREG(status.st_mode) &&
           status.st_uid == geteuid() && status.st_nlink == 1 &&
           !(status.st_mode & 0222) &&
           !lat_aot_v2_module_inspect_file(path, info, NULL, 0);
}

static int cached_module_inspect(const char *path, const uint8_t digest[32],
                                 LatAotModuleInfoV2 *info)
{
    uint8_t codegen_id[32];
    expected_codegen_id(codegen_id);
    return owned_module_inspect(path, info) &&
           !memcmp(info->note.source_sha256, digest, 32) &&
           !memcmp(info->note.codegen_id, codegen_id, 32);
}

typedef struct LatcdCacheEntry {
    char *module_path;
    char *native_path;
    char *tbset_path;
    char *index_path;
    char *module_name;
    uint64_t size;
    struct timespec modified;
    LatSingleCurrent *single;
    uint8_t source_digest[32];
} LatcdCacheEntry;

static void cache_entry_free(gpointer opaque)
{
    LatcdCacheEntry *entry = opaque;
    g_free(entry->module_path);
    g_free(entry->native_path);
    g_free(entry->tbset_path);
    g_free(entry->index_path);
    g_free(entry->module_name);
    g_free(entry->single);
    g_free(entry);
}

static int cache_entry_compare(gconstpointer left, gconstpointer right)
{
    const LatcdCacheEntry *a = *(LatcdCacheEntry *const *)left;
    const LatcdCacheEntry *b = *(LatcdCacheEntry *const *)right;
    if (a->modified.tv_sec != b->modified.tv_sec) {
        return a->modified.tv_sec < b->modified.tv_sec ? -1 : 1;
    }
    if (a->modified.tv_nsec != b->modified.tv_nsec) {
        return a->modified.tv_nsec < b->modified.tv_nsec ? -1 : 1;
    }
    return strcmp(a->module_path, b->module_path);
}

static bool cache_module_name(const char *name, char digest_text[65])
{
    size_t length = strlen(name);
    if (length != 67 && length != 132) {
        return false;
    }
    if (strcmp(name + length - 3, ".so") ||
        (length == 132 && name[64] != '-')) {
        return false;
    }
    size_t hex_length = length == 67 ? 64 : 129;
    for (size_t i = 0; i < hex_length; i++) {
        if (i == 64) {
            continue;
        }
        if (!g_ascii_isxdigit(name[i])) {
            return false;
        }
    }
    memcpy(digest_text, name, 64);
    digest_text[64] = '\0';
    return true;
}

static bool cache_generated_name(const char *name)
{
    size_t length = strlen(name);
    bool suffix = g_str_has_suffix(name, ".so") ||
                  g_str_has_suffix(name, ".native") ||
                  g_str_has_suffix(name, LATCD_NATIVE_ZSTD_SUFFIX) ||
                  g_str_has_suffix(name, ".tbset");
    if (!suffix || length < 68 || name[64] != '-') return false;
    for (size_t i = 0; i < 64; i++) {
        if (!g_ascii_isxdigit(name[i])) return false;
    }
    return true;
}

static bool cache_index_points_to(const char *path, const char *module_name)
{
    gchar *contents = NULL;
    gsize size = 0;
    if (!g_file_get_contents(path, &contents, &size, NULL)) {
        return false;
    }
    char *expected = g_strdup_printf("\"%s\"", module_name);
    bool matches = strstr(contents, expected) != NULL;
    g_free(expected);
    g_free(contents);
    return matches;
}

static bool cache_grace_elapsed(time_t now, time_t then, long grace)
{
    return now >= then && (uint64_t)(now - then) >= (uint64_t)grace;
}

static uint64_t cache_add_regular_file_size(uint64_t total, const char *path)
{
    struct stat status;
    if (lstat(path, &status) || !S_ISREG(status.st_mode) ||
        status.st_size < 0) {
        return total;
    }
    uint64_t size = (uint64_t)status.st_size;
    return size > UINT64_MAX - total ? UINT64_MAX : total + size;
}

static uint64_t superseded_generations_size(const LatcdConfig *config,
                                            uint64_t total)
{
    char *root = g_build_filename(config->cache_dir,
                                  LATCD_SUPERSEDED_DIRNAME, NULL);
    GDir *directory = g_dir_open(root, 0, NULL);
    if (!directory) {
        g_free(root);
        return total;
    }
    const char *batch_name;
    while ((batch_name = g_dir_read_name(directory))) {
        char *batch = g_build_filename(root, batch_name, NULL);
        GDir *batch_directory = g_dir_open(batch, 0, NULL);
        if (batch_directory) {
            const char *name;
            while ((name = g_dir_read_name(batch_directory))) {
                char *path = g_build_filename(batch, name, NULL);
                total = cache_add_regular_file_size(total, path);
                g_free(path);
            }
            g_dir_close(batch_directory);
        }
        g_free(batch);
    }
    g_dir_close(directory);
    g_free(root);
    return total;
}

static char *single_record_path(const LatcdConfig *config, const char *source,
                                const char *suffix)
{
    g_autofree char *name = g_strconcat(source, suffix, NULL);
    return g_build_filename(config->cache_dir, ".tmp", name, NULL);
}

static char *single_pending_path(const LatcdConfig *config, const char *source)
{
    return single_record_path(config, source, ".pending-v4");
}

static bool single_pending_present(const LatcdConfig *config, const char *source)
{
    g_autofree char *path = single_pending_path(config, source);
    struct stat st;
    if (!lstat(path, &st) || errno != ENOENT) return true;
    g_autofree char *eviction = single_record_path(config, source, ".evict-v4");
    return !lstat(eviction, &st) || errno != ENOENT;
}

static bool cache_current_generation_name(const LatcdConfig *config,
                                          const char *name)
{
    if (!cache_generated_name(name)) {
        return false;
    }
    char source_hex[65];
    memcpy(source_hex, name, 64);
    source_hex[64] = '\0';
    if (single_generation_enabled() && single_pending_present(config, source_hex)) return true;
    LatcdCurrentManifest manifest = {0};
    int manifest_result = current_manifest_read(config, source_hex, &manifest);
    if (manifest_result) {
        current_manifest_clear(&manifest);
        /* A malformed or unreadable current manifest is not evidence that
         * generated files are orphaned.  Preserve them until the manifest
         * can be read again; only ENOENT means no current generation. */
        return manifest_result > 0 ? false : true;
    }
    bool current = !strcmp(name, manifest.module) ||
                   !strcmp(name, manifest.native) ||
                   (*manifest.tbset && !strcmp(name, manifest.tbset));
    current_manifest_clear(&manifest);
    return current;
}

static void prune_superseded_generations(const LatcdConfig *config)
{
    char *root = g_build_filename(config->cache_dir,
                                  LATCD_SUPERSEDED_DIRNAME, NULL);
    GDir *directory = g_dir_open(root, 0, NULL);
    if (!directory) {
        g_free(root);
        return;
    }
    long grace = superseded_grace_seconds();
    time_t now = time(NULL);
    const char *batch_name;
    while ((batch_name = g_dir_read_name(directory))) {
        char *batch = g_build_filename(root, batch_name, NULL);
        struct stat status;
        if (lstat(batch, &status) || !S_ISDIR(status.st_mode)) {
            g_free(batch);
            continue;
        }
        if (now < status.st_mtime) {
            struct timespec times[2] = {
                { .tv_nsec = UTIME_OMIT },
                { .tv_nsec = UTIME_NOW },
            };
            if (utimensat(AT_FDCWD, batch, times, AT_SYMLINK_NOFOLLOW)) {
                fprintf(stderr,
                        "latcd: cannot normalize superseded batch time %s: %s\n",
                        batch, strerror(errno));
                g_free(batch);
                continue;
            }
            status.st_mtime = now;
        }
        if (!cache_grace_elapsed(now, status.st_mtime, grace)) {
            g_free(batch);
            continue;
        }
        GDir *batch_directory = g_dir_open(batch, 0, NULL);
        if (batch_directory) {
            const char *name;
            while ((name = g_dir_read_name(batch_directory))) {
                char *path = g_build_filename(batch, name, NULL);
                if (unlink(path) && errno != ENOENT) {
                    fprintf(stderr,
                            "latcd: cannot remove superseded file %s: %s\n",
                            path, strerror(errno));
                }
                g_free(path);
            }
            g_dir_close(batch_directory);
        }
        if (rmdir(batch) && errno != ENOENT) {
            fprintf(stderr, "latcd: cannot remove superseded batch %s: %s\n",
                    batch, strerror(errno));
        }
        g_free(batch);
    }
    g_dir_close(directory);
    g_free(root);
}

static char *create_superseded_batch(const LatcdConfig *config,
                                     const char *source_hex)
{
    char *root = g_build_filename(config->cache_dir,
                                  LATCD_SUPERSEDED_DIRNAME, NULL);
    if (mkdir(root, 0700) && errno != EEXIST) {
        fprintf(stderr, "latcd: cannot create superseded directory %s: %s\n",
                root, strerror(errno));
        g_free(root);
        return NULL;
    }
    time_t now = time(NULL);
    for (unsigned int attempt = 0; attempt < 1000; attempt++) {
        char *batch = g_strdup_printf("%s/%s-%lld-%ld-%u", root, source_hex,
                                      (long long)now, (long)getpid(), attempt);
        if (!mkdir(batch, 0700)) {
            g_free(root);
            return batch;
        }
        if (errno != EEXIST) {
            fprintf(stderr, "latcd: cannot create superseded batch %s: %s\n",
                    batch, strerror(errno));
            g_free(batch);
            g_free(root);
            return NULL;
        }
        g_free(batch);
    }
    g_free(root);
    return NULL;
}

static void reconcile_superseded_generations(const LatcdConfig *config)
{
    GDir *directory = g_dir_open(config->cache_dir, 0, NULL);
    if (!directory) {
        return;
    }
    char *batch = NULL;
    unsigned int moved = 0;
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        if (!cache_generated_name(name) ||
            cache_publication_pinned(config, name, false) ||
            cache_current_generation_name(config, name)) {
            continue;
        }
        if (!batch) {
            batch = create_superseded_batch(config, "reconcile");
        }
        if (!batch) {
            break;
        }
        char *path = g_build_filename(config->cache_dir, name, NULL);
        char *retired = g_build_filename(batch, name, NULL);
        if (rename(path, retired)) {
            if (errno != ENOENT) {
                fprintf(stderr, "latcd: cannot reconcile superseded file %s: %s\n",
                        path, strerror(errno));
            }
        } else {
            moved++;
        }
        g_free(retired);
        g_free(path);
    }
    g_dir_close(directory);
    if (batch && !moved) {
        rmdir(batch);
    }
    g_free(batch);
}

static bool cache_fits(uint64_t total, uint64_t incoming, uint64_t limit)
{
    return total <= limit && incoming <= limit - total;
}

static bool cache_single_index_name(int directory_fd, const char *name)
{
    if (directory_fd < 0 || strlen(name) != 72 || strcmp(name + 64, ".current")) {
        return false;
    }
    char source_name[65];
    memcpy(source_name, name, 64);
    source_name[64] = '\0';
    uint8_t source[32];
    LatSingleCurrent current;
    return !hex_digest(source_name, source) &&
           !lat_single_current_read(directory_fd, source, &current);
}

static bool inspect_cached_single(int fd, const uint8_t source[32],
                                  const LatSingleCurrent *current)
{
    uint8_t build[32];
    if (strlen(LATC_BUILD_ID) != 64 || hex_digest(LATC_BUILD_ID, build) ||
        memcmp(build, current->build_id, 32)) return false;
    LatAotExpectedV2 expected = {
        .available_features = LAT_AOT_FEATURE_LBT | LAT_AOT_FEATURE_LSX | LAT_AOT_FEATURE_LASX,
    };
    memcpy(expected.source_sha256, source, 32);
    expected_codegen_id(expected.codegen_id);
    LatAotModuleInfoV2 info;
    LatTbKeySet requests = {0};
    bool valid = !lat_aot_v2_module_inspect_single_fd(fd, &expected,
        current->module_sha256, current->config_sha256, current->sequence,
        &info, &requests, NULL, 0);
    lat_tb_key_set_destroy(&requests);
    return valid;
}

/* A durable record must precede removing the active reference. Recovery
 * keeps an index that survived and retires only an unreferenced module. */
static int evict_single_cache_entry(const LatcdConfig *config, const LatcdCacheEntry *entry,
                                    GArray *evictions, char *error, size_t error_size)
{
    LatcdSingleEviction eviction = {.sequence = entry->single->sequence};
    digest_hex(entry->source_digest, eviction.source);
    if (single_pending_present(config, eviction.source)) return 1;
    int dir = open(config->cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return 1;
    LatSingleCurrent actual;
    int fd = -1;
    if (!lat_single_current_read(dir, entry->source_digest, &actual) &&
        same_single_current(&actual, entry->single)) {
        fd = lat_single_current_open_module(dir, entry->source_digest, &actual);
    }
    bool valid = fd >= 0 && inspect_cached_single(fd, entry->source_digest, &actual);
    struct stat identity;
    bool have_identity = valid && !fstat(fd, &identity);
    if (fd >= 0) close(fd);
    close(dir);
    if (!valid) return 1;
    g_autofree char *record = single_record_path(config, eviction.source, ".evict-v4");
    g_autofree char *temporary = g_path_get_dirname(record);
    g_autofree char *text = lat_single_current_encode(entry->source_digest, &actual);
    if (!text) return fail(error, error_size, "cannot encode single-generation eviction");
    g_autofree char *staged = write_single_temp(temporary, "single-evict-XXXXXX",
        text, strlen(text), true, error, error_size);
    if (!staged) return -1;
    if (rename(staged, record)) {
        int saved_errno = errno;
        unlink(staged);
        return fail(error, error_size, "cannot record eviction: %s", strerror(saved_errno));
    }
    if (sync_directory(temporary, error, error_size)) return -1;
    if (single_publish_failpoint("LATCD_TEST_CRASH_BEFORE_SINGLE_EVICT_CURRENT")) _exit(88);
    if (unlink(entry->index_path)) {
        return fail(error, error_size, "cannot withdraw single-generation current: %s", strerror(errno));
    }
    g_array_append_val(evictions, eviction);
    if (sync_directory(config->cache_dir, error, error_size)) return -1;
    if (single_publish_failpoint("LATCD_TEST_CRASH_AFTER_SINGLE_EVICT_CURRENT")) _exit(89);
    if (have_identity) retire_native_identity(config, &identity, actual.module_sha256);
    if (unlink(entry->module_path) || sync_directory(config->cache_dir, error, error_size) ||
        unlink(record) || sync_directory(temporary, error, error_size)) {
        if (!error[0]) fail(error, error_size, "cannot finish eviction: %s", strerror(errno));
        return -1;
    }
    if (compile_timing_enabled()) {
        fprintf(stderr, "latcd: single-generation evicted source=%s sequence=%" PRIu64
                " cache_bytes=%" PRIu64 "\n", eviction.source, eviction.sequence, entry->size);
    }
    return 0;
}

static int cache_make_room_impl(const LatcdConfig *config, uint64_t incoming,
                           const char *incoming_name, bool evict,
                           GArray *single_evictions, char *error, size_t error_size)
{
    if (incoming > config->max_cache_bytes) {
        return fail(error, error_size,
                    "compiled module exceeds cache capacity");
    }
    reconcile_superseded_generations(config);
    prune_superseded_generations(config);
    GError *directory_error = NULL;
    GDir *directory = g_dir_open(config->cache_dir, 0, &directory_error);
    if (!directory) {
        int result = fail(error, error_size, "cannot scan cache: %s",
                          directory_error ? directory_error->message :
                          "unknown error");
        g_clear_error(&directory_error);
        return result;
    }
    uint64_t total = superseded_generations_size(config, 0);
    int single_dir = single_generation_enabled() ?
        open(config->cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW) : -1;
    GPtrArray *entries = g_ptr_array_new_with_free_func(cache_entry_free);
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        char digest_text[65];
        bool is_module = cache_module_name(name, digest_text);
        /* For v4 the staged module is already linked, but charged as incoming. */
        if (single_evictions && !strcmp(name, incoming_name)) continue;
        /* Recognize and count v4 without making it a legacy eviction candidate. */
        if (!is_module && !cache_generated_name(name) && !cache_single_index_name(single_dir, name)) {
            continue;
        }
        char *module_path = g_build_filename(config->cache_dir, name, NULL);
        struct stat status;
        if (lstat(module_path, &status) || !S_ISREG(status.st_mode) ||
            status.st_size < 0) {
            g_free(module_path);
            continue;
        }
        if ((uint64_t)status.st_size > UINT64_MAX - total) {
            total = UINT64_MAX;
        } else {
            total += status.st_size;
        }
        if (!is_module) {
            g_free(module_path);
            continue;
        }
        uint8_t digest[32];
        for (size_t i = 0; i < 32; i++) {
            int high = g_ascii_xdigit_value(digest_text[i * 2]);
            int low = g_ascii_xdigit_value(digest_text[i * 2 + 1]);
            digest[i] = (high << 4) | low;
        }
        if (!strcmp(name, incoming_name) ||
            cache_publication_pinned(config, name, true)) {
            g_free(module_path);
            continue;
        }
        /* Keep the currently published generation for this source until the
         * new manifest becomes the commit point. */
        if (!strncmp(name, incoming_name, 64)) {
            g_free(module_path);
            continue;
        }
        if (single_evictions) {
            LatSingleCurrent current;
            if (single_dir >= 0 && !single_pending_present(config, digest_text) &&
                !lat_single_current_read(single_dir, digest, &current) &&
                !strcmp(current.module, name)) {
                LatcdCacheEntry *entry = g_new0(LatcdCacheEntry, 1);
                entry->module_path = module_path;
                entry->index_path = g_strdup_printf("%s/%s.current", config->cache_dir, digest_text);
                entry->size = cache_add_regular_file_size(status.st_size, entry->index_path);
                entry->modified = status.st_mtim;
                entry->single = g_new(LatSingleCurrent, 1);
                *entry->single = current;
                memcpy(entry->source_digest, digest, 32);
                g_ptr_array_add(entries, entry);
            } else {
                g_free(module_path);
            }
            continue;
        }
        LatAotModuleInfoV2 info;
        if (owned_module_inspect(module_path, &info) &&
            !memcmp(info.note.source_sha256, digest, 32)) {
            LatcdCurrentManifest manifest = {0};
            if (current_manifest_read(config, digest_text, &manifest) ||
                strcmp(manifest.module, name)) {
                current_manifest_clear(&manifest);
                g_free(module_path);
                continue;
            }
            LatcdCacheEntry *entry = g_new0(LatcdCacheEntry, 1);
            entry->module_path = module_path;
            entry->index_path = g_strdup_printf("%s/%s.current",
                                                config->cache_dir,
                                                digest_text);
            entry->module_name = g_strdup(name);
            entry->size = status.st_size;
            entry->native_path = g_build_filename(config->cache_dir,
                                                    manifest.native, NULL);
            if (*manifest.tbset) {
                entry->tbset_path = g_build_filename(config->cache_dir,
                                                       manifest.tbset, NULL);
            }
            struct stat auxiliary;
            if (!lstat(entry->native_path, &auxiliary) &&
                S_ISREG(auxiliary.st_mode) && auxiliary.st_size > 0) {
                entry->size += auxiliary.st_size;
            }
            if (entry->tbset_path &&
                !lstat(entry->tbset_path, &auxiliary) &&
                S_ISREG(auxiliary.st_mode) && auxiliary.st_size > 0) {
                entry->size += auxiliary.st_size;
            }
            entry->modified = status.st_mtim;
            g_ptr_array_add(entries, entry);
            current_manifest_clear(&manifest);
        } else {
            g_free(module_path);
        }
    }
    if (single_dir >= 0) close(single_dir);
    g_dir_close(directory);
    g_ptr_array_sort(entries, cache_entry_compare);
    uint64_t evictable = 0;
    for (guint i = 0; i < entries->len; i++) {
        LatcdCacheEntry *entry = g_ptr_array_index(entries, i);
        if (entry->single || cache_index_points_to(entry->index_path, entry->module_name)) {
            evictable = entry->size > UINT64_MAX - evictable ?
                UINT64_MAX : evictable + entry->size;
        }
    }
    if (!cache_fits(total, incoming, config->max_cache_bytes)) {
        uint64_t after = total > evictable ? total - evictable : 0;
        if (!cache_fits(after, incoming, config->max_cache_bytes)) {
            g_ptr_array_free(entries, TRUE);
            return fail(error, error_size,
                        "cache capacity is occupied by non-evictable files");
        }
        if (!evict) {
            g_ptr_array_free(entries, TRUE);
            return 0;
        }
    }
    for (guint i = 0;
         !cache_fits(total, incoming, config->max_cache_bytes) &&
         i < entries->len;
         i++) {
        LatcdCacheEntry *entry = g_ptr_array_index(entries, i);
        if (entry->single) {
            int result = evict_single_cache_entry(config, entry, single_evictions,
                                                  error, error_size);
            if (result < 0) {
                g_ptr_array_free(entries, TRUE);
                return -1;
            }
            if (!result) total = total > entry->size ? total - entry->size : 0;
            continue;
        }
        if (cache_index_points_to(entry->index_path, entry->module_name) &&
            !unlink(entry->index_path)) {
            unlink(entry->module_path);
            if (entry->native_path) unlink(entry->native_path);
            if (entry->tbset_path) unlink(entry->tbset_path);
            total = total > entry->size ? total - entry->size : 0;
        }
    }
    int result = cache_fits(total, incoming, config->max_cache_bytes) ? 0 :
        fail(error, error_size, "cannot reclaim enough cache capacity");
    g_ptr_array_free(entries, TRUE);
    return result;
}

static int cache_make_room(const LatcdConfig *config, uint64_t incoming,
                           const char *incoming_name, bool evict,
                           char *error, size_t error_size)
{
    return cache_make_room_impl(config, incoming, incoming_name, evict, NULL, error, error_size);
}

static void current_manifest_clear(LatcdCurrentManifest *manifest)
{
    g_free(manifest->module);
    g_free(manifest->native);
    g_free(manifest->tbset);
    g_free(manifest->module_sha256);
    g_free(manifest->native_sha256);
    g_free(manifest->native_file_sha256);
    memset(manifest, 0, sizeof(*manifest));
}

static int validate_current_replacement(const LatcdConfig *config,
                                 const char *hex, const char *candidate,
                                 const LatAotModuleInfoV2 *info,
                                 char *error, size_t error_size)
{
    /* cache_lock is held. Observed tbsets need not list every compiled TB. */
    LatcdCurrentManifest previous = {0};
    int result = 0;
    if (!current_manifest_read(config, hex, &previous)) {
        char *old_path = g_build_filename(config->cache_dir,
                                          previous.module, NULL);
        LatAotModuleInfoV2 old_info;
        if (cached_module_inspect(old_path,
            info->note.source_sha256, &old_info) &&
            lat_aot_v2_module_validate_replacement_file(
                old_path, candidate, error, error_size)) {
            result = -1;
        }
        g_free(old_path);
    }
    current_manifest_clear(&previous);
    return result;
}

static int publish_current_index(const LatcdConfig *config, const char *hex,
                                 const char *module_name,
                                 const char *native_name,
                                 const char *tbset_name,
                                 const LatAotModuleInfoV2 *info,
                                 uint64_t published_sequence,
                                 bool new_pair,
                                 char *error, size_t error_size)
{
    int64_t current_started_at_us = g_get_monotonic_time();
    char *candidate = g_build_filename(config->cache_dir, module_name, NULL);
    int validation = validate_current_replacement(config, hex, candidate,
                                                   info, error, error_size);
    g_free(candidate);
    if (validation) {
        return -1;
    }
    char *module_path = g_build_filename(config->cache_dir, module_name, NULL);
    char *native_path = g_build_filename(config->cache_dir, native_name, NULL);
    char *tbset_path = *tbset_name ?
        g_build_filename(config->cache_dir, tbset_name, NULL) : NULL;
    LatcdCurrentManifest selected = {0}, latest = {0};
    bool selected_valid = !current_manifest_read(config, hex, &selected);
    struct stat module_before, native_before, module_after, native_after;
    struct stat tbset_before, tbset_after;
    int module_fd = open_cached_file(module_path, UINT64_MAX, error, error_size);
    int native_fd = open_cached_file(native_path, UINT64_MAX, error, error_size);
    int tbset_fd = tbset_path ?
        open_cached_file(tbset_path, UINT64_MAX, error, error_size) : -1;
    bool pinned = module_fd >= 0 && native_fd >= 0 &&
        !fstat(module_fd, &module_before) && !fstat(native_fd, &native_before) &&
        (!tbset_path || (tbset_fd >= 0 && !fstat(tbset_fd, &tbset_before)));
    LatcdPublicationPin pin = {.cache_dir = config->cache_dir,
        .names = {module_name, native_name, tbset_name, selected.module,
                  selected.native, selected.tbset}, .next = publication_pins};
    publication_pins = &pin;
    /* No publication/eviction lock is needed for the expensive content hashes.
     * Open fds pin both inodes; path and generation checks below guard commit. */
    pthread_mutex_unlock(&cache_lock);
    char *module_sha256 = pinned ? cached_fd_digest(module_fd) : NULL;
    LatcdNativeIdentity native_identity = {0};
    bool native_identity_valid = pinned && !native_identity_from_fd(
        native_fd, native_name, &native_identity, error, error_size);
    pthread_mutex_lock(&cache_lock);
    bool latest_valid = !current_manifest_read(config, hex, &latest);
    bool unchanged = pinned && !lstat(module_path, &module_after) &&
        !lstat(native_path, &native_after) &&
        metadata_equal(&module_before, &module_after) &&
        metadata_equal(&native_before, &native_after) &&
        module_before.st_mode == module_after.st_mode &&
        native_before.st_mode == native_after.st_mode &&
        (!tbset_path || (!lstat(tbset_path, &tbset_after) &&
         metadata_equal(&tbset_before, &tbset_after) &&
         tbset_before.st_mode == tbset_after.st_mode)) &&
        selected_valid == latest_valid && (!selected_valid ||
        (!strcmp(selected.module, latest.module) &&
         !strcmp(selected.native, latest.native) &&
         !strcmp(selected.tbset, latest.tbset) &&
         !g_strcmp0(selected.module_sha256, latest.module_sha256) &&
         !g_strcmp0(selected.native_sha256, latest.native_sha256) &&
         !g_strcmp0(selected.native_file_sha256, latest.native_file_sha256) &&
         selected.native_storage == latest.native_storage &&
         selected.native_size == latest.native_size &&
         selected.native_file_size == latest.native_file_size &&
         selected.published_sequence == latest.published_sequence));
    LatcdPublicationPin **link = &publication_pins;
    while (*link != &pin) link = &(*link)->next;
    *link = pin.next;
    if (module_fd >= 0) close(module_fd);
    if (native_fd >= 0) close(native_fd);
    if (tbset_fd >= 0) close(tbset_fd);
    current_manifest_clear(&selected);
    current_manifest_clear(&latest);
    g_free(module_path);
    g_free(native_path);
    g_free(tbset_path);
    if (!unchanged || !module_sha256 || !native_identity_valid) {
        g_free(module_sha256);
        return fail(error, error_size,
                    "published file set or current changed during digest");
    }
    LatcdCurrentManifest previous = {0};
    bool same_pair = !current_manifest_read(config, hex, &previous) &&
        !strcmp(previous.module, module_name) &&
        !strcmp(previous.native, native_name);
    bool compressed = native_identity.storage == LATCD_NATIVE_STORAGE_ZSTD;
    bool record_pair = new_pair || compressed ||
        (same_pair && previous.module_sha256 && previous.native_sha256);
    if (same_pair &&
        ((previous.module_sha256 && strcmp(previous.module_sha256, module_sha256)) ||
         (previous.native_sha256 &&
          strcmp(previous.native_sha256, native_identity.raw_sha256)) ||
         (previous.native_file_sha256 &&
          strcmp(previous.native_file_sha256, native_identity.file_sha256)) ||
         (previous.native_size && previous.native_size != native_identity.raw_size) ||
         (previous.native_file_size &&
          previous.native_file_size != native_identity.file_size) ||
         (previous.native_storage != native_identity.storage))) {
        current_manifest_clear(&previous);
        g_free(module_sha256);
        return fail(error, error_size, "current module/native pair content changed");
    }
    unsigned version = compressed ? LATCD_MULTI_CURRENT_ZSTD : LATCD_MULTI_CURRENT_RAW;
    current_manifest_clear(&previous);
    char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
    char *temporary = g_build_filename(temporary_dir, "current-XXXXXX", NULL);
    int fd = g_mkstemp_full(temporary, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        g_free(module_sha256);
        g_free(temporary_dir);
        g_free(temporary);
        return fail(error, error_size, "cannot create current index: %s",
                    strerror(errno));
    }
    char codegen[65];
    digest_hex(info->note.codegen_id, codegen);
    GString *contents = g_string_new(NULL);
    g_string_append_printf(contents,
        "{\"version\":%u,\"module\":\"%s\",\"native\":\"%s\","
        "\"tbset\":\"%s\",\"source_sha256\":\"%s\","
        "\"codegen_id\":\"%s\",",
        version, module_name, native_name, tbset_name, hex, codegen);
    if (record_pair) {
        g_string_append_printf(contents,
            "\"module_sha256\":\"%s\",\"native_sha256\":\"%s\",",
            module_sha256, native_identity.raw_sha256);
    }
    if (compressed) {
        g_string_append_printf(contents,
            "\"native_file_sha256\":\"%s\",\"native_storage\":\"%s\","
            "\"native_size\":%" PRIu64 ",\"native_file_size\":%" PRIu64 ",",
            native_identity.file_sha256,
            native_storage_name(native_identity.storage),
            native_identity.raw_size, native_identity.file_size);
    }
    g_string_append_printf(contents, "\"published_sequence\":%" PRIu64 "}\n",
        published_sequence);
    g_free(module_sha256);
    ssize_t written = write(fd, contents->str, contents->len);
    int result = 0;
    if (written != (ssize_t)contents->len || fchmod(fd, 0444)) {
        result = fail(error, error_size, "cannot write current index: %s",
                      strerror(errno));
    } else {
        int64_t sync_started_at_us = g_get_monotonic_time();
        if (fsync(fd)) {
            result = fail(error, error_size, "cannot sync current index: %s",
                          strerror(errno));
        }
        timing_sync_phase(hex, published_sequence, "manifest_fsync",
                          sync_started_at_us);
    }
    g_string_free(contents, TRUE);
    if (close(fd) && !result) {
        result = fail(error, error_size, "cannot close current index: %s",
                      strerror(errno));
    }
    char *final = g_strdup_printf("%s/%s.current", config->cache_dir, hex);
    if (!result) {
        int64_t rename_started_at_us = g_get_monotonic_time();
        if (rename(temporary, final)) {
            result = fail(error, error_size, "cannot publish current index: %s",
                          strerror(errno));
        }
        timing_publish_phase(hex, published_sequence, "manifest_rename",
                             rename_started_at_us);
    }
    if (result) {
        unlink(temporary);
    }
    g_free(final);
    g_free(temporary);
    g_free(temporary_dir);
    if (!result && compile_timing_enabled()) {
        fprintf(stderr,
                "latcd: timing current event=published source=%s "
                "sequence=%" PRIu64 " wall_ms=%" PRIi64
                " monotonic_us=%" PRIi64 "\n",
                hex, published_sequence, elapsed_ms(current_started_at_us),
                g_get_monotonic_time());
    }
    return result;
}

static int migrate_current_native(const LatcdConfig *config, const char *hex,
                                  const uint8_t digest[32],
                                  const char *temporary_dir,
                                  char *error, size_t error_size)
{
    LatcdCurrentManifest current = {0};
    LatcdNativeIdentity identity;
    char *module_path = NULL, *native_path = NULL;
    char *compressed = NULL, *final_native = NULL, *new_native_name = NULL;
    int native_fd = -1;
    int result = -1;
    bool final_staged = false;
    int read_result = current_manifest_read(config, hex, &current);
    if (read_result == 1) return 0;
    if (read_result || !config->compress_native ||
        current.native_storage == LATCD_NATIVE_STORAGE_ZSTD) {
        result = read_result ? -1 : 0;
        goto out;
    }
    module_path = g_build_filename(config->cache_dir, current.module, NULL);
    native_path = g_build_filename(config->cache_dir, current.native, NULL);
    native_fd = open_cached_file(native_path, config->file_size_limit,
                                 error, error_size);
    LatAotModuleInfoV2 info;
    if (native_fd < 0 || !cached_module_inspect(module_path, digest, &info)) {
        if (!error[0]) fail(error, error_size,
                            "cannot validate current native migration");
        goto out;
    }
    /* Keep cache_lock across current lookup, but release it for compression. */
    pthread_mutex_unlock(&cache_lock);
    result = compress_native_fd(native_fd, config->file_size_limit,
                                temporary_dir, &compressed, &identity,
                                error, error_size);
    close(native_fd);
    native_fd = -1;
    pthread_mutex_lock(&cache_lock);
    if (result) goto out;
    LatcdCurrentManifest latest = {0};
    int latest_result = current_manifest_read(config, hex, &latest);
    bool current_unchanged = !latest_result &&
        !strcmp(current.module, latest.module) &&
        !strcmp(current.native, latest.native) &&
        !strcmp(current.tbset, latest.tbset);
    current_manifest_clear(&latest);
    if (!current_unchanged) {
        result = 0;
        goto out;
    }
    if (!g_str_has_suffix(current.native, ".native")) {
        result = fail(error, error_size, "cannot migrate native suffix %s",
                      current.native);
        goto out;
    }
    new_native_name = g_strdup_printf("%.*s%s",
        (int)(strlen(current.native) - strlen(".native")), current.native,
        LATCD_NATIVE_ZSTD_SUFFIX);
    final_native = g_build_filename(config->cache_dir, new_native_name, NULL);
    if (link(compressed, final_native)) {
        result = fail(error, error_size, "cannot stage migrated native: %s",
                      strerror(errno));
        goto out;
    }
    final_staged = true;
    if (unlink(compressed) || sync_directory(temporary_dir, error, error_size)) {
        if (!error[0]) fail(error, error_size,
                            "cannot retire compressed native staging link");
        goto out;
    }
    compressed[0] = '\0';
    if (sync_directory(config->cache_dir, error, error_size)) goto out;
    result = publish_current_index(config, hex, current.module,
        new_native_name, current.tbset, &info, current.published_sequence,
        false, error, error_size);
    if (result) goto out;
    final_staged = false;
    remove_superseded_generation(config, hex, current.module,
                                 new_native_name, current.tbset);
    result = 1;
out:
    if (native_fd >= 0) close(native_fd);
    if (compressed && *compressed) unlink(compressed);
    if (final_staged && final_native) unlink(final_native);
    g_free(final_native);
    g_free(new_native_name);
    g_free(compressed);
    g_free(native_path);
    g_free(module_path);
    current_manifest_clear(&current);
    return result;
}

static unsigned manifest_version(const char *contents)
{
    const char *field = strstr(contents, "\"version\":");
    if (!field) return 0;
    const char *begin = field + strlen("\"version\":");
    char *end = NULL;
    unsigned long value = strtoul(begin, &end, 10);
    if (end == begin || (*end != ',' && *end != '}') ||
        (value != LATCD_MULTI_CURRENT_RAW && value != LATCD_MULTI_CURRENT_ZSTD)) {
        return 0;
    }
    return (unsigned)value;
}

static uint64_t manifest_u64(const char *contents, const char *name)
{
    char *prefix = g_strdup_printf("\"%s\":", name);
    const char *field = strstr(contents, prefix);
    g_free(prefix);
    if (!field) return 0;
    const char *begin = field + strlen(name) + 3;
    char *end = NULL;
    errno = 0;
    unsigned long long value = g_ascii_strtoull(begin, &end, 10);
    if (errno || end == begin || (*end != ',' && *end != '}') ||
        begin[0] == '-' || begin[0] == '+') {
        return 0;
    }
    return value;
}

static char *manifest_string(const char *contents, const char *field)
{
    char *prefix = g_strdup_printf("\"%s\":\"", field);
    const char *begin = strstr(contents, prefix);
    g_free(prefix);
    if (!begin) return NULL;
    begin = strchr(begin, ':') + 2;
    const char *end = strchr(begin, '\"');
    if (!end || end - begin >= 192 ||
        memchr(begin, '/', end - begin)) return NULL;
    return g_strndup(begin, end - begin);
}

static int current_manifest_read(const LatcdConfig *config, const char *hex,
                                 LatcdCurrentManifest *manifest)
{
    char *path = g_strdup_printf("%s/%s.current", config->cache_dir, hex);
    gchar *contents = NULL;
    gsize size = 0;
    GError *read_error = NULL;
    if (!g_file_get_contents(path, &contents, &size, &read_error)) {
        int missing = read_error && read_error->domain == G_FILE_ERROR &&
                      read_error->code == G_FILE_ERROR_NOENT;
        g_clear_error(&read_error);
        g_free(path);
        errno = missing ? ENOENT : EIO;
        return missing ? 1 : -1;
    }
    g_free(path);
    unsigned version = size && size < 4096 ? manifest_version(contents) : 0;
    if (!version) {
        g_free(contents);
        errno = ENOEXEC;
        return -1;
    }
    manifest->version = version;
    manifest->module = manifest_string(contents, "module");
    manifest->native = manifest_string(contents, "native");
    manifest->tbset = manifest_string(contents, "tbset");
    manifest->module_sha256 = manifest_string(contents, "module_sha256");
    manifest->native_sha256 = manifest_string(contents, "native_sha256");
    manifest->native_file_sha256 = manifest_string(contents,
                                                   "native_file_sha256");
    char *storage = manifest_string(contents, "native_storage");
    manifest->native_size = manifest_u64(contents, "native_size");
    manifest->native_file_size = manifest_u64(contents, "native_file_size");
    if (!storage || !strcmp(storage, "raw")) {
        manifest->native_storage = LATCD_NATIVE_STORAGE_RAW;
    } else if (!strcmp(storage, "zstd")) {
        manifest->native_storage = LATCD_NATIVE_STORAGE_ZSTD;
    } else {
        g_free(storage);
        current_manifest_clear(manifest);
        g_free(contents);
        errno = ENOEXEC;
        return -1;
    }
    g_free(storage);
    const char *sequence = strstr(contents, "\"published_sequence\":");
    const char *sequence_value = sequence ? strchr(sequence, ':') + 1 : NULL;
    char *end = NULL;
    manifest->published_sequence = sequence ?
        g_ascii_strtoull(sequence_value, &end, 10) : 0;
    bool native_suffix = manifest->native &&
        (manifest->native_storage == LATCD_NATIVE_STORAGE_ZSTD ?
         g_str_has_suffix(manifest->native, LATCD_NATIVE_ZSTD_SUFFIX) :
         g_str_has_suffix(manifest->native, ".native"));
    bool native_metadata = version == LATCD_MULTI_CURRENT_RAW ||
        (manifest->native_size && manifest->native_file_size &&
         manifest->native_file_sha256 &&
         strlen(manifest->native_file_sha256) == 64);
    int result = !manifest->module || !manifest->native || !manifest->tbset ||
        strlen(manifest->module) <= 3 ||
        strcmp(manifest->module + strlen(manifest->module) - 3, ".so") ||
        !native_suffix || !native_metadata ||
        (*manifest->tbset && (strlen(manifest->tbset) <= 6 ||
         strcmp(manifest->tbset + strlen(manifest->tbset) - 6, ".tbset"))) ||
        strncmp(manifest->module, hex, 64) ||
        strncmp(manifest->native, hex, 64) ||
        (*manifest->tbset && strncmp(manifest->tbset, hex, 64)) ||
        !sequence || end == sequence_value || (*end != ',' && *end != '}');
    g_free(contents);
    if (result) {
        current_manifest_clear(manifest);
        errno = ENOEXEC;
    }
    return result;
}

/*
 * 被取代的模块代在宽限期内不得删除：运行中的进程可能仍映射并执行它们。
 * 默认 600 秒，可用 LATCD_SUPERSEDED_GRACE_SECONDS 调整（0 表示立即删除）。
 */
static long superseded_grace_seconds(void)
{
    const char *text = getenv("LATCD_SUPERSEDED_GRACE_SECONDS");
    if (text && *text) {
        char *end = NULL;
        errno = 0;
        long parsed = strtol(text, &end, 10);
        if (!errno && end && *end == '\0' && parsed >= 0 &&
            parsed <= INT_MAX) {
            return parsed;
        }
    }
    return 600;
}

static void remove_superseded_generation(const LatcdConfig *config,
                                         const char *source_hex,
                                         const char *module_name,
                                         const char *native_name,
                                         const char *tbset_name)
{
    GDir *directory = g_dir_open(config->cache_dir, 0, NULL);
    if (!directory) return;
    char prefix[66];
    snprintf(prefix, sizeof(prefix), "%s-", source_hex);
    char *batch = NULL;
    unsigned int moved = 0;
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        bool generated = g_str_has_suffix(name, ".so") ||
                         g_str_has_suffix(name, ".native") ||
                         g_str_has_suffix(name, LATCD_NATIVE_ZSTD_SUFFIX) ||
                         g_str_has_suffix(name, ".tbset");
        if (!generated || !g_str_has_prefix(name, prefix) ||
            cache_publication_pinned(config, name, false) ||
            !strcmp(name, module_name) || !strcmp(name, native_name) ||
            !strcmp(name, tbset_name)) {
            continue;
        }
        char *path = g_build_filename(config->cache_dir, name, NULL);
        if (!batch) {
            batch = create_superseded_batch(config, source_hex);
        }
        if (!batch) {
            g_free(path);
            break;
        }
        char *retired = g_build_filename(batch, name, NULL);
        if (rename(path, retired)) {
            if (errno != ENOENT) {
                fprintf(stderr, "latcd: cannot retire superseded file %s: %s\n",
                        path, strerror(errno));
            }
        } else {
            moved++;
        }
        g_free(retired);
        g_free(path);
    }
    g_dir_close(directory);
    if (batch && !moved) {
        rmdir(batch);
    }
    g_free(batch);
    prune_superseded_generations(config);
}

/* Publish a newer complete observed-key set when the current module already
 * contains every key.  Return 1 if the current generation changed or stopped
 * being usable and the caller must fall back to a full compile. */
static int publish_covered_tbset(const LatcdConfig *config,
                                 const char *complete_tbset,
                                 const uint8_t digest[32],
                                 uint64_t published_sequence,
                                 LatcdResponseV2 *response)
{
    char error[sizeof(response->message)] = {0};
    gchar *tbset_data = NULL;
    gsize tbset_size = 0;
    char *temporary_dir = NULL;
    char *temporary = NULL;
    char *final_tbset = NULL;
    char *tbset_name = NULL;
    char *module_path = NULL;
    char *native_path = NULL;
    bool tbset_staged = false;
    int result = -1;
    memcpy(response->source_sha256, digest, 32);
    if (!g_file_get_contents(complete_tbset, &tbset_data,
                             &tbset_size, NULL)) {
        fail(error, sizeof(error), "cannot read complete TB set");
        goto out;
    }
    char source_hex[65];
    digest_hex(digest, source_hex);
    LatFileDigest *checksum = lat_file_digest_new();
    lat_file_digest_update(checksum, (const guchar *)tbset_data, tbset_size);
    tbset_name = g_strdup_printf("%s-%s.tbset", source_hex,
                                  lat_file_digest_get_hex(checksum));
    lat_file_digest_free(checksum);
    final_tbset = g_build_filename(config->cache_dir, tbset_name, NULL);
    temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
    temporary = g_build_filename(temporary_dir, "published-XXXXXX", NULL);
    int fd = g_mkstemp_full(temporary, O_RDWR | O_CLOEXEC, 0600);
    bool stage_failed = fd < 0;
    gsize offset = 0;
    while (!stage_failed && offset < tbset_size) {
        ssize_t written = write(fd, tbset_data + offset,
                                tbset_size - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            stage_failed = true;
        } else {
            offset += written;
        }
    }
    if (!stage_failed && fchmod(fd, 0444)) {
        stage_failed = true;
    }
    if (!stage_failed) {
        int64_t sync_started_at_us = g_get_monotonic_time();
        if (fsync(fd)) stage_failed = true;
        timing_sync_phase(source_hex, published_sequence, "tbset_fsync",
                          sync_started_at_us);
    }
    if (fd >= 0 && close(fd)) stage_failed = true;
    if (stage_failed) {
        fail(error, sizeof(error), "cannot stage complete TB set: %s",
             strerror(errno));
        goto out;
    }

    pthread_mutex_lock(&cache_lock);
    LatcdCurrentManifest manifest = {0};
    LatAotModuleInfoV2 info;
    bool covered = !current_manifest_read(config, source_hex, &manifest) &&
                   *manifest.tbset;
    if (covered) {
        module_path = g_build_filename(config->cache_dir,
                                        manifest.module, NULL);
        native_path = g_build_filename(config->cache_dir,
                                        manifest.native, NULL);
        covered = cached_module_inspect(module_path, digest, &info) &&
                  !access(native_path, R_OK) &&
                  !lat_aot_v2_module_validate_tbset_file(
                      module_path, complete_tbset, error, sizeof(error));
    }
    if (!covered) {
        current_manifest_clear(&manifest);
        pthread_mutex_unlock(&cache_lock);
        result = 1;
        goto out;
    }
    if (strcmp(manifest.tbset, tbset_name)) {
        if (cache_make_room(config, tbset_size, manifest.module, false,
                            error, sizeof(error))) {
            if (!error[0]) {
                fail(error, sizeof(error),
                     "cannot publish complete TB set: %s", strerror(errno));
            }
            current_manifest_clear(&manifest);
            pthread_mutex_unlock(&cache_lock);
            goto out;
        }
        int64_t rename_started_at_us = g_get_monotonic_time();
        if (rename(temporary, final_tbset)) {
            fail(error, sizeof(error),
                 "cannot publish complete TB set: %s", strerror(errno));
            current_manifest_clear(&manifest);
            pthread_mutex_unlock(&cache_lock);
            goto out;
        }
        timing_publish_phase(source_hex, published_sequence, "tbset_rename",
                             rename_started_at_us);
        temporary[0] = '\0';
        tbset_staged = true;
        int64_t sync_started_at_us = g_get_monotonic_time();
        if (sync_directory(config->cache_dir, error, sizeof(error))) {
            current_manifest_clear(&manifest);
            pthread_mutex_unlock(&cache_lock);
            goto out;
        }
        timing_sync_phase(source_hex, published_sequence,
                          "cache_dir_pre_manifest", sync_started_at_us);
        const char *failpoint = getenv("LATCD_TEST_FAIL_BEFORE_MANIFEST");
        if (failpoint && *failpoint && !access(failpoint, F_OK)) {
            unlink(failpoint);
            fail(error, sizeof(error),
                 "injected failure before manifest commit");
            current_manifest_clear(&manifest);
            pthread_mutex_unlock(&cache_lock);
            goto out;
        }
    }
    if (publish_current_index(config, source_hex, manifest.module,
                              manifest.native, tbset_name, &info,
                              published_sequence, false, error, sizeof(error))) {
        current_manifest_clear(&manifest);
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    tbset_staged = false;
    char sync_error[128] = {0};
    int64_t post_manifest_sync_started_at_us = g_get_monotonic_time();
    if (sync_directory(config->cache_dir, sync_error,
                       sizeof(sync_error))) {
        fprintf(stderr,
                "latcd: committed covered-TB manifest sync failed: %s\n",
                sync_error);
    }
    timing_sync_phase(source_hex, published_sequence,
                      "cache_dir_post_manifest",
                      post_manifest_sync_started_at_us);
    if (compile_timing_enabled()) {
        fprintf(stderr,
                "latcd: timing current event=durable source=%s "
                "sequence=%" PRIu64 " monotonic_us=%" PRIi64 "\n",
                source_hex, published_sequence, g_get_monotonic_time());
    }
    char cleanup_error[128] = {0};
    if (cache_make_room(config, 0, "", true, cleanup_error,
                        sizeof(cleanup_error))) {
        fprintf(stderr, "latcd: post-publish cache cleanup failed: %s\n",
                cleanup_error);
    }
    remove_superseded_generation(config, source_hex, manifest.module,
                                 manifest.native, tbset_name);
    utimensat(AT_FDCWD, module_path, NULL, AT_SYMLINK_NOFOLLOW);
    snprintf(error, sizeof(error), "published covered TB set: %s",
             module_path);
    current_manifest_clear(&manifest);
    pthread_mutex_unlock(&cache_lock);
    response->status = LATCD_STATUS_OK;
    result = 0;
out:
    if (result < 0) {
        response->status = LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message, error[0] ? error : "unknown error",
                  sizeof(response->message));
    } else if (!result) {
        g_strlcpy(response->message, error, sizeof(response->message));
    }
    if (temporary && *temporary) unlink(temporary);
    if (tbset_staged) unlink(final_tbset);
    g_free(native_path);
    g_free(module_path);
    g_free(tbset_name);
    g_free(final_tbset);
    g_free(temporary);
    g_free(temporary_dir);
    g_free(tbset_data);
    return result;
}

static int preserve_current_keys(const LatcdConfig *config, const char *hex,
                                 const uint8_t digest[32],
                                 const char *requested,
                                 const char *temporary_dir, char **output,
                                 char *error, size_t error_size)
{
    if (!requested) {
        return 0;
    }
    LatcdCurrentManifest previous = {0};
    LatTbKeySet old_keys = {0}, incoming = {0}, complete = {0};
    LatAotModuleInfoV2 info;
    int result = 0;
    pthread_mutex_lock(&cache_lock);
    char *module = !current_manifest_read(config, hex, &previous) ?
        g_build_filename(config->cache_dir, previous.module, NULL) : NULL;
    if (module && cached_module_inspect(module, digest, &info)) {
        result = lat_aot_v2_module_read_tbset_file(module, &info, &old_keys,
                                                   error, error_size);
    }
    g_free(module);
    current_manifest_clear(&previous);
    pthread_mutex_unlock(&cache_lock);
    if (result || !old_keys.count) {
        goto out;
    }
    if (lat_tb_key_set_read_file(requested, digest, &incoming,
                                 error, error_size) ||
        lat_tb_key_set_union(&old_keys, &incoming, &complete,
                              error, error_size)) {
        result = -1;
        goto out;
    }
    char *path = g_build_filename(temporary_dir, "retained-XXXXXX", NULL);
    int fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        result = fail(error, error_size, "cannot create retained TB set: %s",
                      strerror(errno));
    } else {
        result = lat_tb_key_set_write_fd(fd, &complete, error, error_size);
        if (close(fd) && !result) {
            result = fail(error, error_size, "cannot close retained TB set: %s",
                          strerror(errno));
        }
    }
    if (result) {
        unlink(path);
        g_free(path);
    } else {
        *output = path;
    }
out:
    lat_tb_key_set_destroy(&old_keys);
    lat_tb_key_set_destroy(&incoming);
    lat_tb_key_set_destroy(&complete);
    return result;
}

static bool first_generation_has_no_current(const LatcdConfig *config, const char *source)
{
    g_autofree char *name = g_strdup_printf("%s.current", source);
    g_autofree char *path = g_build_filename(config->cache_dir, name, NULL);
    struct stat st;
    return lstat(path, &st) && errno == ENOENT;
}

static char *write_single_temp(const char *dir, const char *name,
                               const void *data, size_t size, bool durable,
                               char *error, size_t error_size)
{
    char *path = g_build_filename(dir, name, NULL);
    int fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && !write_fd_all(fd, data, size, error, error_size) &&
              !fchmod(fd, 0444) && (!durable || !fsync(fd));
    if (fd >= 0 && close(fd)) ok = false;
    if (!ok) {
        if (!error[0]) fail(error, error_size, "cannot write %s: %s", name, strerror(errno));
        if (fd >= 0) unlink(path);
        g_free(path);
        return NULL;
    }
    return path;
}

static bool single_publish_failpoint(const char *name)
{
    const char *marker = getenv(name);
    return marker && *marker && !unlink(marker);
}

/* A configured job is a first generation only. There is no previous-format
 * manifest to restore or native image to retain. */
static int commit_single_module(const LatcdConfig *config, const char *temporary,
    const char *candidate, const LatTbKeySet *requests, const LatcdEffectiveConfig *effective,
    const LatcdSingleCandidate *early, GArray *evictions, char *error, size_t error_size)
{
    const uint8_t *source = requests->source_sha256;
    char source_hex[65], module_hash[65];
    digest_hex(source, source_hex);
    LatSingleCurrent current = {.sequence = requests->sequence};
    memcpy(current.config_sha256, effective->digest, 32);
    if (hex_digest(LATC_BUILD_ID, current.build_id)) {
        fail(error, error_size, "invalid single-generation build identity");
        return LATCD_STATUS_INVALID_MODULE;
    }
    bool pinned = early->fd >= 0;
    int fd;
    struct stat staged;
    bool want_identity = trusted_identities_enabled();
    struct stat identity_before, identity_verified;
    bool stable_identity;
    if (pinned) {
        if (!early->valid) {
            g_strlcpy(error, early->error, error_size);
            return LATCD_STATUS_INVALID_MODULE;
        }
        if (!single_candidate_unchanged(candidate, &early->identity)) {
            fail(error, error_size, "single-generation candidate changed after handoff");
            return LATCD_STATUS_INVALID_MODULE;
        }
        fd = early->fd;
        staged = early->identity;
        identity_before = early->identity;
        stable_identity = want_identity;
        memcpy(current.module_sha256, early->digest, sizeof(current.module_sha256));
    } else {
        fd = open(candidate, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0 || fstat(fd, &staged) || !S_ISREG(staged.st_mode) ||
            staged.st_uid != geteuid() || staged.st_nlink != 1 || staged.st_size <= 0 ||
            fchmod(fd, 0444)) {
            if (fd >= 0) close(fd);
            fail(error, error_size, "cannot protect single-generation candidate");
            return LATCD_STATUS_IO_ERROR;
        }
        stable_identity = want_identity && !fstat(fd, &identity_before);
        if (!single_candidate_inspect(fd, requests, effective, current.module_sha256,
                                      error, error_size)) {
            close(fd);
            return LATCD_STATUS_INVALID_MODULE;
        }
    }
    stable_identity = stable_identity && !fstat(fd, &identity_verified) &&
        metadata_equal(&identity_before, &identity_verified);
    int64_t sync_started = g_get_monotonic_time();
    bool sync_attempted = pinned && early->sync_attempted;
    if (sync_attempted && early->sync_errno) {
        fail(error, error_size, "cannot sync single-generation module: %s",
             strerror(early->sync_errno));
        return LATCD_STATUS_IO_ERROR;
    }
    int sync_error = sync_attempted ? 0 : fsync(fd);
    if ((!pinned && close(fd)) || sync_error) {
        fail(error, error_size, "cannot sync single-generation module");
        return LATCD_STATUS_IO_ERROR;
    }
    timing_sync_phase(source_hex, current.sequence,
                      sync_attempted ? "module_fsync_already_complete" : "module_fsync",
                      sync_started);
    digest_hex(current.module_sha256, module_hash);
    snprintf(current.module, sizeof(current.module), "%s-%s.so", source_hex, module_hash);
    g_autofree char *text = lat_single_current_encode(source, &current);
    if (!text) {
        fail(error, error_size, "cannot encode single-generation current");
        return LATCD_STATUS_INVALID_MODULE;
    }
    g_autofree char *final = g_build_filename(config->cache_dir, current.module, NULL);
    g_autofree char *index = g_strdup_printf("%s/%s.current", config->cache_dir, source_hex);
    g_autofree char *pending = single_pending_path(config, source_hex);
    g_autofree char *candidate_directory = g_path_get_dirname(candidate);
    g_autofree char *record_temp = NULL;
    g_autofree char *index_temp = NULL;
    bool recorded = false, linked = false, renamed = false;
    int status = LATCD_STATUS_IO_ERROR;
    pthread_mutex_lock(&cache_lock);
    if (!first_generation_has_no_current(config, source_hex) ||
        single_pending_present(config, source_hex)) {
        status = LATCD_STATUS_INVALID_MODULE;
        fail(error, error_size, "existing single-generation state prevents publication");
        goto done;
    }
    record_temp = write_single_temp(temporary, "single-txn-XXXXXX", text,
                                    strlen(text), true, error, error_size);
    if (!record_temp || link(record_temp, pending)) goto done;
    recorded = true;
    if (unlink(record_temp) || sync_directory(temporary, error, error_size)) goto done;
    struct stat before_link;
    stable_identity = stable_identity && !lstat(candidate, &before_link) &&
        metadata_equal(&identity_verified, &before_link);
    if (pinned && !single_candidate_unchanged(candidate, &staged)) {
        fail(error, error_size, "single-generation candidate changed before publication");
        status = LATCD_STATUS_INVALID_MODULE;
        goto done;
    }
    if (link(candidate, final)) goto done;
    linked = true;
    struct stat installed;
    if (unlink(candidate) || lstat(final, &installed) || installed.st_dev != staged.st_dev ||
        installed.st_ino != staged.st_ino || installed.st_nlink != 1 ||
        sync_directory(candidate_directory, error, error_size) ||
        sync_directory(config->cache_dir, error, error_size)) goto done;
    if (cache_make_room_impl(config, (uint64_t)staged.st_size + strlen(text),
                             current.module, true, evictions, error, error_size)) goto done;
    index_temp = write_single_temp(temporary, "single-current-XXXXXX", text,
                                   strlen(text), true, error, error_size);
    if (!index_temp) goto done;
    if (single_publish_failpoint("LATCD_TEST_FAIL_BEFORE_MANIFEST")) {
        fail(error, error_size, "injected failure before single-generation current rename");
        goto done;
    }
    /* link is not a substitute for the current rename: the current is the
     * commit point, and readers require a single immutable link. */
    if (!first_generation_has_no_current(config, source_hex) || rename(index_temp, index)) goto done;
    renamed = true;
    if (single_publish_failpoint("LATCD_TEST_FAIL_AFTER_SINGLE_CURRENT_RENAME")) {
        fail(error, error_size, "injected failure syncing renamed single-generation current");
        goto done;
    }
    if (sync_directory(config->cache_dir, error, error_size) ||
        sync_directory(temporary, error, error_size) || mark_single_warm(config)) goto done;
    if (compile_timing_enabled()) {
        fprintf(stderr, "latcd: timing current event=durable source=%s sequence=%" PRIu64
                " monotonic_us=%" PRIi64 "\n", source_hex, current.sequence,
                g_get_monotonic_time());
    }
    if (single_publish_failpoint("LATCD_TEST_CRASH_AFTER_SINGLE_DURABLE")) _exit(87);
    if (want_identity) {
        int64_t start = g_get_monotonic_time();
        struct stat final_stat;
        /* Link/unlink changes ctime; record only the finalized file identity. */
        bool published = stable_identity && !lstat(final, &final_stat) &&
            S_ISREG(final_stat.st_mode) && final_stat.st_uid == geteuid() &&
            !(final_stat.st_mode & 0222) && final_stat.st_nlink == 1 &&
            metadata_equal(&installed, &final_stat) &&
            final_stat.st_dev == identity_verified.st_dev &&
            final_stat.st_ino == identity_verified.st_ino &&
            final_stat.st_size == identity_verified.st_size &&
            final_stat.st_mtim.tv_sec == identity_verified.st_mtim.tv_sec &&
            final_stat.st_mtim.tv_nsec == identity_verified.st_mtim.tv_nsec &&
            publish_file_identity(config, true, &final_stat, current.module_sha256);
        if (compile_timing_enabled()) {
            fprintf(stderr, "latcd: timing native_identity source=%s result=%s elapsed_us=%" PRIi64 "\n",
                    source_hex, published ? "published" : "unavailable",
                    g_get_monotonic_time() - start);
        }
    }
    status = LATCD_STATUS_OK;
    snprintf(error, error_size, "published: %s", current.module);
done:
    if (status && !error[0]) fail(error, error_size, "cannot publish single generation: %s", strerror(errno));
    if (status && !renamed && recorded) {
        char cleanup_error[128];
        if ((!linked || (!unlink(final) &&
              !sync_directory(config->cache_dir, cleanup_error, sizeof(cleanup_error)))) &&
            !unlink(pending)) {
            sync_directory(temporary, cleanup_error, sizeof(cleanup_error));
        }
    }
    if (index_temp && !renamed) unlink(index_temp);
    if (record_temp) unlink(record_temp);
    pthread_mutex_unlock(&cache_lock);
    return status;
}

static void offline_remove_directory(const char *path)
{
    GDir *dir = path ? g_dir_open(path, 0, NULL) : NULL;
    if (!dir) return;
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        g_autofree char *entry = g_build_filename(path, name, NULL);
        struct stat st;
        if (!lstat(entry, &st) && S_ISDIR(st.st_mode)) offline_remove_directory(entry);
        else unlink(entry);
    }
    g_dir_close(dir);
    rmdir(path);
}

static void offline_release_cfg_locked(LatcdService *service)
{
    service->offline_cfg_threads = 0;
    pthread_cond_broadcast(&service->ready);
}

static void offline_plan_free(LatcdOfflinePlan *plan)
{
    if (!plan) return;
    if (plan->gate >= 0) close(plan->gate);
    if (plan->child > 0) {
        int status;
        kill(-plan->child, SIGKILL);
        kill(plan->child, SIGKILL);
        while (waitpid(plan->child, &status, 0) < 0 && errno == EINTR) {}
    }
    if (plan->client >= 0) close(plan->client);
    offline_remove_directory(plan->directory);
    if (plan->preparing) {
        pthread_mutex_lock(&plan->preparing->lock);
        offline_release_cfg_locked(plan->preparing);
        pthread_mutex_unlock(&plan->preparing->lock);
    }
    atomic_store(plan->reserved, false);
    g_free(plan->directory);
    g_free(plan->snapshot);
    g_free(plan->output);
    g_free(plan->raw);
    g_free(plan->canonical);
    g_free(plan);
}

static bool offline_client_gone(int fd)
{
    struct pollfd connection = {.fd = fd, .events = POLLIN};
    return poll(&connection, 1, 0) > 0;
}

static bool offline_plan_live(const LatcdOfflinePlan *plan)
{
    return g_get_monotonic_time() < plan->expires && !offline_client_gone(plan->client);
}

static bool offline_plan_matches_job(const LatcdOfflinePlan *plan, const LatcdJob *job)
{
    return plan && job->single_static_requests && plan->sequence == job->accepted_sequence &&
        !memcmp(plan->source, job->digest, 32) &&
        !memcmp(plan->config, job->effective.digest, 32) && offline_plan_live(plan);
}

static bool source_plan_enabled(const char *snapshot)
{
    const char *selection = getenv("LATC_TBSET_SELECTION");
    const char *write_cfg = getenv("LATC_WRITE_PLAN_CFG");
    const char *reuse_cfg = getenv("LATC_REUSE_PLAN_CFG");
    /* Match the planned-module defaults, without masking invalid overrides. */
    if ((write_cfg && *write_cfg && strcmp(write_cfg, "1")) ||
        (reuse_cfg && *reuse_cfg && strcmp(reuse_cfg, "1")) ||
        !g_strcmp0(selection, "exact") || !g_strcmp0(selection, "exact-static"))
        return false;
    int fd = open(snapshot, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool pe = lat_pe_image_has_magic_fd_v2(fd);
    close(fd);
    return !pe;
}

static const char *offline_plan_build(LatcdOfflinePlan *plan, const char *tbset,
                                      uint64_t sequence, const char *source,
                                      const LatTbKeySet *requests, uint32_t compiler_threads)
{
    if (!plan) return NULL;
    LatTbKeySet raw = {0};
    char error[128];
    bool same = sequence == plan->sequence && offline_plan_live(plan) &&
        !lat_tb_key_set_read_file(plan->raw, plan->source, &raw, error, sizeof(error)) &&
        !raw.sequence && raw.count == requests->count &&
        !memcmp(raw.keys, requests->keys, sizeof(*raw.keys) * raw.count);
    lat_tb_key_set_destroy(&raw);
    bool parallel_cfg_write = compiler_threads >= 2 &&
        requests->count >= LATCD_OFFLINE_CFG_WRITE_MIN_KEYS &&
        g_strcmp0(getenv("LATCD_OFFLINE_CFG_WRITE_OVERLAP"), "0");
    char grant = parallel_cfg_write ? 'P' : 'G';
    if (parallel_cfg_write && compiler_threads >= 3 &&
        g_strcmp0(getenv("LATCD_OFFLINE_CLOSURE_PARALLEL"), "0")) {
        grant = '0' + MIN(compiler_threads, 4u);
    }
    if (same &&
        !link(tbset, plan->canonical) && send(plan->gate, &grant, 1, MSG_NOSIGNAL) == 1) {
        int64_t deadline = g_get_monotonic_time() + LATCD_OFFLINE_ANALYSIS_US;
        while (!stop_requested && g_get_monotonic_time() < deadline) {
            int status;
            pid_t waited = waitpid(plan->child, &status, WNOHANG);
            if (waited == plan->child) {
                plan->child = 0;
                if (WIFEXITED(status) && !WEXITSTATUS(status)) {
                    fprintf(stderr, "latcd: offline CFG reused source=%s\n", source);
                    return plan->output;
                }
                break;
            }
            if (waited < 0 && errno != EINTR) break;
            g_usleep(20 * 1000);
        }
    }
    fprintf(stderr, "latcd: offline CFG unavailable; using ordinary plan source=%s\n", source);
    return NULL;
}

static int publish_single_snapshot(const LatcdConfig *config, uint32_t worker_index,
    const char *snapshot, const char *tbset, const uint8_t source[32], uint64_t sequence,
    LatcdResponseV2 *response, LatcdJob *job)
{
    char error[sizeof(response->message)] = {0};
    g_autofree char *temporary = g_build_filename(config->cache_dir, ".tmp", NULL);
    g_autofree char *module = NULL;
    g_autofree char *stage = NULL;
    g_autofree char *effective_path = NULL;
    g_autofree char *request_path = NULL;
    g_autofree char *static_path = NULL;
    g_autofree char *plan_root = NULL;
    g_autofree char *plan_path = NULL;
    LatcdSourcePlan source_plan = {.sequence = sequence};
    LatTbKeySet requests = {0};
    LatcdSingleCandidate early = {
        .requests = &requests, .effective = &job->effective, .fd = -1,
    };
    int status = LATCD_STATUS_BAD_REQUEST;
    memcpy(response->source_sha256, source, 32);
    gsize size;
    const void *bytes = g_bytes_get_data(job->effective.bytes, &size);
    effective_path = write_single_temp(temporary, "effective-XXXXXX", bytes, size,
                                       false, error, sizeof(error));
    if (!effective_path) {
        status = LATCD_STATUS_IO_ERROR;
        goto done;
    }
    if (job->source_only) {
        status = LATCD_STATUS_IO_ERROR;
        if (source_plan_enabled(snapshot)) {
            plan_root = g_build_filename(temporary, "single-plan-XXXXXX", NULL);
            if (!g_mkdtemp(plan_root)) {
                g_clear_pointer(&plan_root, g_free);
                fail(error, sizeof(error), "cannot stage static plan: %s", strerror(errno));
                goto done;
            }
            static_path = g_build_filename(plan_root, "input.tbset", NULL);
            plan_path = g_build_filename(plan_root, "plan", NULL);
            source_plan.directory = plan_path;
        } else {
            static_path = g_build_filename(temporary, "single-static-XXXXXX", NULL);
            int static_fd = g_mkstemp_full(static_path, O_RDWR | O_CLOEXEC, 0600);
            if (static_fd < 0 || close(static_fd)) {
                fail(error, sizeof(error), "cannot stage static TB set: %s", strerror(errno));
                goto done;
            }
        }
        if (run_compiler(config, worker_index, job->compiler_threads,
                job->competing, LATCD_SHARDS_DEFAULT,
                snapshot, NULL, false, effective_path, NULL, false,
                NULL, NULL, NULL, static_path, source, NULL, &source_plan, NULL,
                error, sizeof(error))) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto done;
        }
        tbset = static_path;
    }
    status = LATCD_STATUS_BAD_REQUEST;
    uint32_t key_flags = source_key_flags(job->pe32);
    if (lat_tb_key_set_read_file_mode(tbset, source, NULL, key_flags, &requests,
                                     error, sizeof(error)) ||
        !requests.count) goto done;
    if (plan_path && requests.sequence != sequence) {
        fail(error, sizeof(error), "static plan TB set does not match the admitted sequence");
        goto done;
    }
    bool first_canonical_set = requests.sequence == 1;
    requests.sequence = sequence;
    status = LATCD_STATUS_IO_ERROR;
    if (!plan_path) {
        request_path = g_build_filename(temporary, "single-requests-XXXXXX", NULL);
        int fd = g_mkstemp_full(request_path, O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) goto done;
        int write_result = lat_tb_key_set_write_fd_mode(fd, &requests, key_flags,
                                                        error, sizeof(error));
        if (close(fd) || write_result) goto done;
    }
    /* The compiler may create, truncate or unlink its output. Reserve a
     * directory, not an output filename another worker can reuse.
     */
    stage = g_build_filename(temporary, "single-stage-XXXXXX", NULL);
    if (!g_mkdtemp(stage)) {
        fail(error, sizeof(error), "cannot reserve single-generation staging directory: %s",
             strerror(errno));
        g_clear_pointer(&stage, g_free);
        goto done;
    }
    module = g_build_filename(stage, "module.so", NULL);
    const char *prepared = plan_path ? plan_path : first_canonical_set ? offline_plan_build(
        job->offline_plan, tbset, sequence, job->source_key, &requests, job->compiler_threads) : NULL;
    if (!prepared) g_clear_pointer(&job->offline_plan, offline_plan_free);
    if (stop_requested) goto done;
    bool overlap = prepared && job->single_static_requests && !job->competing &&
        job->compiler_threads >= 4 &&
        g_strcmp0(getenv("LATCD_SINGLE_GEN_PARALLEL_PUBLICATION"), "0");
    job->compiler_attempts++;
    if (run_compiler(config, worker_index, job->compiler_threads, job->competing,
            prepared || job->shard_schedule == LATCD_SHARDS_DEFER_MEMORY ?
                job->shard_schedule : LATCD_SHARDS_DEFAULT,
            snapshot, tbset, false, effective_path, request_path ? request_path : tbset,
            job->single_static_requests, NULL, NULL,
            NULL, module, source, prepared, NULL, overlap ? &early : NULL,
            error, sizeof(error))) {
        status = LATCD_STATUS_COMPILE_FAILED;
        goto done;
    }
    g_clear_pointer(&job->offline_plan, offline_plan_free);
    /* Keep the canonical input until commit, but retire compiler-only files. */
    if ((request_path && unlink(request_path)) || unlink(effective_path) || unlink(snapshot) ||
        (g_strcmp0(tbset, job->tbset) && unlink(tbset))) {
        fail(error, sizeof(error), "cannot retire single-generation compiler scratch: %s", strerror(errno));
        goto done;
    }
    offline_remove_directory(plan_root);
    job->single_evictions = g_array_new(FALSE, FALSE, sizeof(LatcdSingleEviction));
    status = commit_single_module(config, temporary, module, &requests, &job->effective,
                                  &early, job->single_evictions, error, sizeof(error));
done:
    if (early.fd >= 0) close(early.fd);
    g_clear_pointer(&job->offline_plan, offline_plan_free);
    if (module) unlink(module);
    if (stage) rmdir(stage);
    if (request_path) unlink(request_path);
    if (effective_path) unlink(effective_path);
    if (static_path) unlink(static_path);
    offline_remove_directory(plan_root);
    lat_tb_key_set_destroy(&requests);
    response->status = status;
    g_strlcpy(response->message, error[0] ? error : "single-generation staging failed",
              sizeof(response->message));
    return status ? -1 : 0;
}

static void finish_single_publication(const LatcdConfig *config, const LatcdJob *job)
{
    char error[128] = {0};
    g_autofree char *pending = single_pending_path(config, job->source_key);
    g_autofree char *temporary = g_path_get_dirname(pending);
    g_autofree char *keys_dir = job->tbset ? g_path_get_dirname(job->tbset) : NULL;
    /* The record also pins the pair from eviction until source state is installed. */
    if ((keys_dir && ((unlink(job->tbset) && errno != ENOENT) ||
                      sync_directory(keys_dir, error, sizeof(error)))) ||
        unlink(pending) || sync_directory(temporary, error, sizeof(error))) {
        fprintf(stderr, "latcd: single-generation cleanup pending for %s: %s\n",
                job->source_key, error[0] ? error : strerror(errno));
    }
}

static int read_single_pending(int directory_fd, const char *name,
                               const uint8_t source[32], LatSingleCurrent *current)
{
    int fd = openat(directory_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    char text[1024];
    ssize_t size = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_nlink == 1 && !(st.st_mode & 0222) && st.st_size > 0 &&
        st.st_size < (off_t)sizeof(text)) size = pread(fd, text, st.st_size, 0);
    close(fd);
    return size > 0 && size == st.st_size ?
        lat_single_current_decode(text, size, source, current) : -1;
}

static bool same_single_current(const LatSingleCurrent *a, const LatSingleCurrent *b)
{
    return a->sequence == b->sequence && !strcmp(a->module, b->module) &&
           !memcmp(a->build_id, b->build_id, 32) &&
           !memcmp(a->config_sha256, b->config_sha256, 32) &&
           !memcmp(a->module_sha256, b->module_sha256, 32);
}

/* The cache owner is exclusive, and no RPC handlers run until recovery ends. */
static void recover_single_transactions(const LatcdConfig *config, const char *temporary)
{
    if (!single_generation_enabled()) return;
    int cache = open(config->cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (cache < 0) return;
    int tmp = open(temporary, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    DIR *entries = tmp >= 0 ? fdopendir(tmp) : NULL;
    if (!entries) {
        if (tmp >= 0) close(tmp);
        close(cache);
        return;
    }
    uint8_t build[32];
    if (strlen(LATC_BUILD_ID) != 64 || hex_digest(LATC_BUILD_ID, build)) {
        closedir(entries);
        close(cache);
        return;
    }
    const struct dirent *entry;
    while ((entry = readdir(entries))) {
        const char *name = entry->d_name;
        uint8_t digest[32];
        if (strlen(name) <= 64) continue;
        bool eviction = !strcmp(name + 64, ".evict-v4");
        if ((!eviction && strcmp(name + 64, ".pending-v4")) || hex_digest(name, digest)) continue;
        char source[65], error[128] = {0};
        digest_hex(digest, source);
        if (memcmp(source, name, 64)) continue;
        g_autofree char *other = g_strconcat(source, eviction ? ".pending-v4" : ".evict-v4", NULL);
        struct stat st;
        if (!fstatat(tmp, other, &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT) continue;
        LatSingleCurrent candidate, active;
        if (read_single_pending(tmp, name, digest, &candidate) ||
            memcmp(candidate.build_id, build, 32)) continue;
        int found = lat_single_current_read(cache, digest, &active);
        if (found < 0 || (!found && !same_single_current(&active, &candidate))) {
            fprintf(stderr, "latcd: retained conflicting single-generation transaction source=%s\n", source);
            continue;
        }
        bool active_visible = !found;
        int fd = lat_single_current_open_module(cache, digest, &candidate);
        if (fd < 0 && errno != ENOENT) continue;
        struct stat identity;
        bool have_identity = false;
        if (fd >= 0) {
            bool validated = inspect_cached_single(fd, digest, &candidate);
            if (active_visible && validated && fsync(fd)) validated = false;
            have_identity = validated && !active_visible && !fstat(fd, &identity);
            close(fd);
            if (!validated) {
                fprintf(stderr, "latcd: retained invalid single-generation candidate source=%s\n", source);
                continue;
            }
        } else if (active_visible) {
            /* Only an unfinished first publication with its exact reference
             * and a genuinely absent module can return to cold admission. */
            if (eviction) continue;
            g_autofree char *index = g_strconcat(source, ".current", NULL);
            if (unlinkat(cache, index, 0)) continue;
            active_visible = false;
        }
        if (fsync(cache) || (active_visible && !eviction && mark_single_warm(config))) continue;
        if (!active_visible && fd >= 0) {
            if (have_identity) retire_native_identity(config, &identity, candidate.module_sha256);
            if (unlinkat(cache, candidate.module, 0) || fsync(cache)) continue;
        }
        if (active_visible && !eviction) {
            g_autofree char *keys_dir = g_build_filename(config->cache_dir, ".tbsets", NULL);
            g_autofree char *keys_name = configured_tbset_name(source, candidate.config_sha256, false);
            g_autofree char *keys = g_build_filename(keys_dir, keys_name, NULL);
            g_autofree char *static_name = configured_tbset_name(source, candidate.config_sha256, true);
            g_autofree char *static_keys = g_build_filename(keys_dir, static_name, NULL);
            /* Source-only jobs have no canonical input directory. */
            bool keys_dir_present = !lstat(keys_dir, &st);
            if (!keys_dir_present && errno != ENOENT) continue;
            if ((unlink(keys) && errno != ENOENT) ||
                (unlink(static_keys) && errno != ENOENT) ||
                (keys_dir_present && sync_directory(keys_dir, error, sizeof(error)))) continue;
        }
        if (!unlinkat(tmp, name, 0) && !fsync(tmp)) {
            const char *result = eviction ? (active_visible ? "cancelled eviction of" : "finished evicting") :
                (active_visible ? "recovered durable" : "rolled back");
            fprintf(stderr, "latcd: %s single-generation publication source=%s sequence=%" PRIu64 "\n",
                    result, source, candidate.sequence);
        }
    }
    closedir(entries);
    close(cache);
}

static int publish_snapshot(const LatcdConfig *config, uint32_t worker_index,
                            const char *snapshot, const char *compile_tbset,
                            const char *complete_tbset,
                            bool static_tbset,
                            const uint8_t digest[32],
                            uint64_t published_sequence,
                            LatcdResponseV2 *response,
                            LatcdJob *timing_job)
{
    if (timing_job && timing_job->effective.bytes) {
        return publish_single_snapshot(config, worker_index, snapshot, complete_tbset,
                                        digest, published_sequence, response, timing_job);
    }
    char error[sizeof(response->message)] = {0};
    char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
    char *module = NULL;
    char *native = NULL;
    char *native_publish = NULL;
    char *tbset_copy = NULL;
    char *final_module = NULL;
    char *final_native = NULL;
    char *final_tbset = NULL;
    char *base_native = NULL;
    char *base_module = NULL;
    char *retained_tbset = NULL;
    char *module_name = NULL;
    char *native_name = NULL;
    char *tbset_name = NULL;
    gchar *tbset_data = NULL;
    gsize tbset_size = 0;
    bool module_staged = false;
    bool native_staged = false;
    bool tbset_staged = false;
    int status = LATCD_STATUS_IO_ERROR;
    memcpy(response->source_sha256, digest, 32);
    char hex[65];
    digest_hex(digest, hex);
    char tbset_hex[65] = {0};
    if (complete_tbset) {
        if (!g_file_get_contents(complete_tbset, &tbset_data,
                                 &tbset_size, NULL)) {
            fail(error, sizeof(error), "cannot read validated TB set");
            goto out;
        }
        LatFileDigest *checksum = lat_file_digest_new();
        lat_file_digest_update(checksum, (const guchar *)tbset_data, tbset_size);
        if (static_tbset) {
            /* A checked compile must stage a fresh generation even when
             * its keys match the currently published generation. */
            lat_file_digest_update(checksum, (const guchar *)snapshot,
                              strlen(snapshot));
        }
        g_strlcpy(tbset_hex, lat_file_digest_get_hex(checksum),
                  sizeof(tbset_hex));
        lat_file_digest_free(checksum);
    }
    module_name = complete_tbset ?
        g_strdup_printf("%s-%s.so", hex, tbset_hex) :
        g_strdup_printf("%s.so", hex);
    const char *native_suffix = config->compress_native ?
        LATCD_NATIVE_ZSTD_SUFFIX : ".native";
    native_name = complete_tbset ?
        g_strdup_printf("%s-%s%s", hex, tbset_hex, native_suffix) :
        g_strdup_printf("%s%s", hex, native_suffix);
    tbset_name = complete_tbset ?
        g_strdup_printf("%s-%s.tbset", hex, tbset_hex) : g_strdup("");
    final_module = g_build_filename(config->cache_dir, module_name, NULL);
    final_native = g_build_filename(config->cache_dir, native_name, NULL);
    if (complete_tbset) {
        final_tbset = g_build_filename(config->cache_dir, tbset_name, NULL);
    }

    LatAotModuleInfoV2 info;
    pthread_mutex_lock(&cache_lock);
    LatcdCurrentManifest current = {0};
    if (!static_tbset && !current_manifest_read(config, hex, &current)) {
        char *current_module = g_build_filename(config->cache_dir,
                                                 current.module, NULL);
        char *current_native = g_build_filename(config->cache_dir,
                                                 current.native, NULL);
        char *current_tbset = *current.tbset ?
            g_build_filename(config->cache_dir, current.tbset, NULL) : NULL;
        bool current_hit = cached_module_inspect(current_module, digest, &info) &&
            !access(current_native, R_OK) &&
            (!complete_tbset || (current_tbset && !access(current_tbset, R_OK) &&
             !lat_aot_v2_module_validate_tbset_file(current_module,
                 complete_tbset, error, sizeof(error))));
        if (current_hit) {
            g_free(module_name);
            g_free(native_name);
            g_free(tbset_name);
            g_free(final_module);
            g_free(final_native);
            g_free(final_tbset);
            module_name = g_strdup(current.module);
            native_name = g_strdup(current.native);
            tbset_name = g_strdup(current.tbset);
            final_module = current_module;
            final_native = current_native;
            final_tbset = current_tbset;
        } else {
            g_free(current_module);
            g_free(current_native);
            g_free(current_tbset);
        }
    }
    current_manifest_clear(&current);
    bool cache_hit = !static_tbset &&
        cached_module_inspect(final_module, digest, &info) &&
        !access(final_native, R_OK) &&
        (!complete_tbset || !access(final_tbset, R_OK));
    if (cache_hit && complete_tbset) {
        cache_hit = !lat_aot_v2_module_inspect_and_validate_tbset_file(
            final_module, complete_tbset, &info, error, sizeof(error));
    }
    if (cache_hit) {
        int publish_result = publish_current_index(
            config, hex, module_name, native_name, tbset_name, &info,
            published_sequence, false, error, sizeof(error));
        if (publish_result) {
            pthread_mutex_unlock(&cache_lock);
            goto out;
        }
        char sync_error[128] = {0};
        int64_t sync_started_at_us = g_get_monotonic_time();
        if (sync_directory(config->cache_dir, sync_error,
                           sizeof(sync_error))) {
            fprintf(stderr,
                    "latcd: committed cache-hit manifest sync failed: %s\n",
                    sync_error);
        }
        timing_sync_phase(hex, published_sequence, "cache_dir_post_manifest",
                          sync_started_at_us);
        if (compile_timing_enabled()) {
            fprintf(stderr,
                    "latcd: timing current event=durable source=%s "
                    "sequence=%" PRIu64 " monotonic_us=%" PRIi64 "\n",
                    hex, published_sequence, g_get_monotonic_time());
        }
        remove_superseded_generation(config, hex, module_name, native_name,
                                     tbset_name);
        utimensat(AT_FDCWD, final_module, NULL, AT_SYMLINK_NOFOLLOW);
        pthread_mutex_unlock(&cache_lock);
        snprintf(error, sizeof(error), "cache hit: %s", final_module);
        status = LATCD_STATUS_OK;
        goto out;
    }
    if (!static_tbset && complete_tbset && compile_tbset &&
        strcmp(compile_tbset, complete_tbset)) {
        LatcdCurrentManifest previous = {0};
        if (!current_manifest_read(config, hex, &previous)) {
            int migration = migrate_current_native(config, hex, digest,
                temporary_dir, error, sizeof(error));
            if (migration < 0) {
                fprintf(stderr, "latcd: raw native migration deferred: %s\n",
                        error[0] ? error : "unknown error");
                error[0] = '\0';
            }
            if (migration != 0) {
                current_manifest_clear(&previous);
                (void)current_manifest_read(config, hex, &previous);
            }
            if (persisted_manifest_valid(config, hex, digest)) {
                if (snapshot_current_pair(config, &previous, digest, temporary_dir,
                                         &base_native, &base_module,
                                         error, sizeof(error))) {
                    current_manifest_clear(&previous);
                    pthread_mutex_unlock(&cache_lock);
                    goto out;
                }
                if (!base_native) {
                    char *cached_base = g_build_filename(config->cache_dir,
                                                          previous.native, NULL);
                    int result = snapshot_cached_file(cached_base, temporary_dir,
                        config->file_size_limit, &base_native,
                        error, sizeof(error));
                    g_free(cached_base);
                    if (result) {
                        current_manifest_clear(&previous);
                        pthread_mutex_unlock(&cache_lock);
                        goto out;
                    }
                }
            }
        }
        current_manifest_clear(&previous);
    }
    pthread_mutex_unlock(&cache_lock);
    if (!base_native && preserve_current_keys(config, hex, digest, complete_tbset,
                              temporary_dir, &retained_tbset,
                              error, sizeof(error))) {
        goto out;
    }
    const char *full_compile_tbset =
        retained_tbset ? retained_tbset : complete_tbset;
    if (!base_native) {
        compile_tbset = full_compile_tbset;
    }

    module = g_build_filename(temporary_dir, "module-XXXXXX", NULL);
    int placeholder = g_mkstemp_full(module, O_RDWR | O_CLOEXEC, 0600);
    if (placeholder < 0) {
        fail(error, sizeof(error), "cannot reserve module path: %s",
             strerror(errno));
        goto out;
    }
    close(placeholder);
    unlink(module);
    native = g_build_filename(temporary_dir, "native-XXXXXX", NULL);
    placeholder = g_mkstemp_full(native, O_RDWR | O_CLOEXEC, 0600);
    if (placeholder < 0) {
        fail(error, sizeof(error), "cannot reserve native image path: %s",
             strerror(errno));
        goto out;
    }
    close(placeholder);
    unlink(native);
    if (timing_job) timing_job->compiler_attempts++;
    uint32_t compiler_threads = timing_job ? timing_job->compiler_threads : 0;
    bool competing = timing_job && timing_job->competing;
    int compiler_result = run_compiler(config, worker_index,
                                       compiler_threads, competing, LATCD_SHARDS_DEFAULT, snapshot,
                                       compile_tbset, static_tbset, NULL, NULL, false,
                                       base_native, base_module, native,
                                       module, digest, NULL, NULL, NULL, error, sizeof(error));
    if (compiler_result) {
        if (!base_native) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto out;
        }
        /*
         * Some translated TBs cannot be merged with an older native image,
         * although a clean full compile emits them successfully.  Preserve
         * the active generation and retry without the incremental base.
         */
        fprintf(stderr,
                "latcd: incremental compile failed, retrying full compile: %s\n",
                error[0] ? error : "unknown error");
        unlink(module);
        unlink(native);
        error[0] = '\0';
        if (preserve_current_keys(config, hex, digest, complete_tbset,
                                  temporary_dir, &retained_tbset,
                                  error, sizeof(error))) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto out;
        }
        full_compile_tbset = retained_tbset ? retained_tbset : complete_tbset;
        if (timing_job) {
            timing_job->compiler_attempts++;
            timing_job->compile_retries++;
            timing_job->full_fallbacks++;
        }
        compiler_result = run_compiler(config, worker_index,
                                       compiler_threads, competing, LATCD_SHARDS_DEFAULT, snapshot,
                                       full_compile_tbset, static_tbset, NULL, NULL, false,
                                       NULL, NULL, native, module, digest, NULL, NULL, NULL,
                                       error, sizeof(error));
        if (compiler_result) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto out;
        }
        unlink(base_native);
        g_clear_pointer(&base_native, g_free);
        if (base_module) unlink(base_module);
        g_clear_pointer(&base_module, g_free);
    }
    uint8_t codegen_id[32];
    expected_codegen_id(codegen_id);
    int inspect_result = complete_tbset ?
        lat_aot_v2_module_inspect_and_validate_tbset_file(
            module, complete_tbset, &info, error, sizeof(error)) :
        lat_aot_v2_module_inspect_file(module, &info,
                                       error, sizeof(error));
    bool retry_full = inspect_result && complete_tbset && base_native;
    if (retry_full) {
        /*
         * Incremental merging can omit requested TBs even though a full
         * compile can emit them.  Replace a partially covered incremental
         * result with a full compile before publishing it.
         */
        unlink(module);
        unlink(native);
        error[0] = '\0';
        if (preserve_current_keys(config, hex, digest, complete_tbset,
                                  temporary_dir, &retained_tbset,
                                  error, sizeof(error))) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto out;
        }
        full_compile_tbset = retained_tbset ? retained_tbset : complete_tbset;
        if (timing_job) {
            timing_job->compiler_attempts++;
            timing_job->compile_retries++;
            timing_job->full_fallbacks++;
        }
        compiler_result = run_compiler(config, worker_index,
                                       compiler_threads, competing, LATCD_SHARDS_DEFAULT, snapshot,
                                       full_compile_tbset, static_tbset, NULL, NULL, false,
                                       NULL, NULL, native, module, digest, NULL, NULL, NULL,
                                       error, sizeof(error));
        if (compiler_result) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto out;
        }
        inspect_result = lat_aot_v2_module_inspect_and_validate_tbset_file(
            module, complete_tbset, &info, error, sizeof(error));
    }
    if (inspect_result || memcmp(info.note.source_sha256, digest, 32) ||
        memcmp(info.note.codegen_id, codegen_id, 32)) {
        if (!error[0]) {
            snprintf(error, sizeof(error),
                     "compiled module source or codegen identity mismatch");
        }
        status = LATCD_STATUS_INVALID_MODULE;
        goto out;
    }
    if (retained_tbset && lat_aot_v2_module_validate_tbset_file(
            module, retained_tbset, error, sizeof(error))) {
        status = LATCD_STATUS_INVALID_MODULE;
        goto out;
    }
    int64_t file_sync_started = g_get_monotonic_time();
    if (chmod(module, 0444) || chmod(native, 0444)) {
        fail(error, sizeof(error), "cannot protect compiled output: %s",
             strerror(errno));
        goto out;
    }
    int64_t module_sync_started_at_us = g_get_monotonic_time();
    if (sync_file(module, error, sizeof(error))) goto out;
    timing_sync_phase(hex, published_sequence, "module_fsync",
                      module_sync_started_at_us);
    int64_t native_sync_started_at_us = g_get_monotonic_time();
    if (sync_file(native, error, sizeof(error))) goto out;
    timing_sync_phase(hex, published_sequence, "native_fsync",
                      native_sync_started_at_us);
    if (compile_timing_enabled()) {
        fprintf(stderr,
                "latcd: timing sync source=%s wall_ms=%" PRIi64 "\n",
                hex, (g_get_monotonic_time() - file_sync_started) / 1000);
    }
    struct stat module_status, native_status;
    if (lstat(module, &module_status) || !S_ISREG(module_status.st_mode) ||
        lstat(native, &native_status) || !S_ISREG(native_status.st_mode)) {
        fail(error, sizeof(error), "cannot inspect compiled output: %s",
             strerror(errno));
        goto out;
    }
    native_publish = native;
    struct stat native_publish_status = native_status;
    if (config->compress_native) {
        int64_t compression_started = g_get_monotonic_time();
        int native_fd = open(native, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        LatcdNativeIdentity identity;
        int compression_result = native_fd < 0 ? -1 : compress_native_fd(
            native_fd, config->file_size_limit, temporary_dir,
            &native_publish, &identity, error, sizeof(error));
        if (native_fd >= 0) close(native_fd);
        if (compression_result ||
            lstat(native_publish, &native_publish_status) ||
            !S_ISREG(native_publish_status.st_mode)) {
            if (!error[0]) fail(error, sizeof(error),
                                "cannot inspect compressed native output");
            native_publish = native;
            goto out;
        }
        fprintf(stderr, "latcd: compressed native raw=%" PRIu64
                " file=%" PRIu64 "\n", identity.raw_size, identity.file_size);
        if (compile_timing_enabled()) {
            fprintf(stderr,
                    "latcd: timing zstd source=%s wall_ms=%" PRIi64
                    " raw=%" PRIu64 " file=%" PRIu64
                    " sequence=%" PRIu64 "\n",
                    hex, (g_get_monotonic_time() - compression_started) / 1000,
                    identity.raw_size, identity.file_size, published_sequence);
        }
    }
    if (complete_tbset) {
        tbset_copy = g_build_filename(temporary_dir, "published-XXXXXX", NULL);
        int fd = g_mkstemp_full(tbset_copy, O_RDWR | O_CLOEXEC, 0600);
        bool stage_failed = fd < 0;
        if (!stage_failed &&
            (write(fd, tbset_data, tbset_size) != (ssize_t)tbset_size ||
             fchmod(fd, 0444))) {
            stage_failed = true;
        }
        if (!stage_failed) {
            int64_t sync_started_at_us = g_get_monotonic_time();
            if (fsync(fd)) stage_failed = true;
            timing_sync_phase(hex, published_sequence, "tbset_fsync",
                              sync_started_at_us);
        }
        if (fd >= 0 && close(fd)) stage_failed = true;
        if (stage_failed) {
            fail(error, sizeof(error), "cannot stage published TB set: %s",
                 strerror(errno));
            goto out;
        }
    }

    /*
     * Recompilation must never overwrite a file referenced by current, even
     * when the requested set has not changed.  link() below also refuses any
     * unexpected collision instead of replacing an existing generation.
     */
    char *generation = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
                                                       module, -1);
    g_free(module_name);
    g_free(native_name);
    g_free(tbset_name);
    g_free(final_module);
    g_free(final_native);
    g_free(final_tbset);
    module_name = g_strdup_printf("%s-%s.so", hex, generation);
    native_name = g_strdup_printf("%s-%s%s", hex, generation,
                                  config->compress_native ?
                                  LATCD_NATIVE_ZSTD_SUFFIX : ".native");
    tbset_name = complete_tbset ?
        g_strdup_printf("%s-%s.tbset", hex, generation) : g_strdup("");
    final_module = g_build_filename(config->cache_dir, module_name, NULL);
    final_native = g_build_filename(config->cache_dir, native_name, NULL);
    final_tbset = complete_tbset ?
        g_build_filename(config->cache_dir, tbset_name, NULL) : NULL;
    g_free(generation);

    pthread_mutex_lock(&cache_lock);
    if (validate_current_replacement(config, hex, module, &info,
                                      error, sizeof(error))) {
        status = LATCD_STATUS_INVALID_MODULE;
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    uint64_t incoming = (uint64_t)module_status.st_size +
                        (uint64_t)native_publish_status.st_size + tbset_size;
    if (cache_make_room(config, incoming, module_name, false,
                        error, sizeof(error))) {
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    if (!link(module, final_module)) {
        module_staged = true;
    }
    if (module_staged && !link(native_publish, final_native)) {
        native_staged = true;
    }
    if (native_staged && complete_tbset &&
        !link(tbset_copy, final_tbset)) {
        tbset_staged = true;
    }
    if (!module_staged || !native_staged ||
        (complete_tbset && !tbset_staged)) {
        if (!error[0]) {
            fail(error, sizeof(error), "cannot publish compiled files: %s",
                 strerror(errno));
        }
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    /* Drop and persist temporary links before current can reference this
     * generation: the loader requires each published file to have one link. */
    if (unlink(module) || unlink(native_publish) ||
        (tbset_copy && unlink(tbset_copy))) {
        if (!error[0]) {
            fail(error, sizeof(error), "cannot retire staged links: %s",
                 strerror(errno));
        }
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    int64_t temporary_sync_started_at_us = g_get_monotonic_time();
    if (sync_directory(temporary_dir, error, sizeof(error))) {
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    timing_sync_phase(hex, published_sequence, "temporary_dir_sync",
                      temporary_sync_started_at_us);
    module[0] = '\0';
    if (native_publish == native) native[0] = '\0';
    else native_publish[0] = '\0';
    if (tbset_copy) {
        tbset_copy[0] = '\0';
    }
    int64_t cache_sync_started_at_us = g_get_monotonic_time();
    if (sync_directory(config->cache_dir, error, sizeof(error))) {
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    timing_sync_phase(hex, published_sequence, "cache_dir_pre_manifest",
                      cache_sync_started_at_us);
    const char *failpoint = getenv("LATCD_TEST_FAIL_BEFORE_MANIFEST");
    if (failpoint && *failpoint && !access(failpoint, F_OK)) {
        unlink(failpoint);
        fail(error, sizeof(error), "injected failure before manifest commit");
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    int publish_result = publish_current_index(
        config, hex, module_name, native_name, tbset_name, &info,
        published_sequence, true, error, sizeof(error));
    if (publish_result) {
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    module_staged = native_staged = tbset_staged = false;
    char sync_error[128] = {0};
    int64_t post_manifest_sync_started_at_us = g_get_monotonic_time();
    if (sync_directory(config->cache_dir, sync_error,
                       sizeof(sync_error))) {
        fprintf(stderr, "latcd: committed manifest directory sync failed: %s\n",
                sync_error);
    }
    timing_sync_phase(hex, published_sequence, "cache_dir_post_manifest",
                      post_manifest_sync_started_at_us);
    if (compile_timing_enabled()) {
        fprintf(stderr,
                "latcd: timing current event=durable source=%s "
                "sequence=%" PRIu64 " monotonic_us=%" PRIi64 "\n",
                hex, published_sequence, g_get_monotonic_time());
    }
    remove_superseded_generation(config, hex, module_name, native_name,
                                 tbset_name);
    char cleanup_error[128] = {0};
    if (cache_make_room(config, 0, "", true, cleanup_error,
                        sizeof(cleanup_error))) {
        fprintf(stderr, "latcd: post-publish cache cleanup failed: %s\n",
                cleanup_error);
    }
    pthread_mutex_unlock(&cache_lock);
    snprintf(error, sizeof(error), "published: %s", final_module);
    status = LATCD_STATUS_OK;
out:
    response->status = status;
    g_strlcpy(response->message, error[0] ? error : "unknown error",
              sizeof(response->message));
    if (module && *module) unlink(module);
    if (native && *native) unlink(native);
    if (native_publish && native_publish != native && *native_publish)
        unlink(native_publish);
    if (tbset_copy && *tbset_copy) unlink(tbset_copy);
    if (module_staged) unlink(final_module);
    if (native_staged) unlink(final_native);
    if (tbset_staged) unlink(final_tbset);
    g_free(tbset_data);
    if (retained_tbset) {
        unlink(retained_tbset);
    }
    g_free(retained_tbset);
    if (base_native) unlink(base_native);
    g_free(base_native);
    if (base_module) unlink(base_module);
    g_free(base_module);
    g_free(final_tbset);
    g_free(final_native);
    g_free(final_module);
    g_free(tbset_name);
    g_free(native_name);
    g_free(module_name);
    g_free(tbset_copy);
    if (native_publish && native_publish != native)
        g_free(native_publish);
    g_free(native);
    g_free(module);
    g_free(temporary_dir);
    return status ? -1 : 0;
}

static int process_request(const LatcdConfig *config, int source_fd,
                           int tbset_fd, bool static_tbset,
                           LatcdResponseV2 *response)
{
    char error[sizeof(response->message)] = {0};
    char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
    char *snapshot = NULL;
    char *tbset = NULL;
    char *canonical = NULL;
    int result = -1;
    if (ensure_private_directory(config->cache_dir, error, sizeof(error)) ||
        ensure_private_directory(temporary_dir, error, sizeof(error))) {
        response->status = LATCD_STATUS_IO_ERROR;
        goto out;
    }
    struct stat identity;
    if (snapshot_source(source_fd, temporary_dir, config->max_input, &snapshot,
                        response->source_sha256, &identity, NULL,
                        error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_SOURCE;
        goto out;
    }
    if (single_generation_enabled()) {
        int dir = open(config->cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (dir < 0) {
            response->status = LATCD_STATUS_IO_ERROR;
            fail(error, sizeof(error), "cannot inspect single-generation cache: %s",
                 strerror(errno));
            goto out;
        }
        LatSingleCurrent current;
        int found = !lat_single_current_read(dir, response->source_sha256, &current);
        close(dir);
        char source[65];
        digest_hex(response->source_sha256, source);
        if (found || single_pending_present(config, source)) {
            response->status = LATCD_STATUS_INVALID_MODULE;
            fail(error, sizeof(error), "single-generation cache requires effective configuration");
            goto out;
        }
    }
    publish_file_identity(config, false, &identity, response->source_sha256);
    if (tbset_fd >= 0 && snapshot_tbset(
            tbset_fd, snapshot, temporary_dir, response->source_sha256, false,
            static_tbset ? NULL : config, NULL, &tbset,
            error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        goto out;
    }
    if (tbset && static_tbset &&
        prepare_static_tbset(config, response->source_sha256, tbset,
                             &canonical, error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        goto out;
    }
    if (tbset && !static_tbset &&
        merge_tbset(config, response->source_sha256, tbset,
                               &canonical, NULL, error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        goto out;
    }
    result = publish_snapshot(config, 0, snapshot,
                              canonical ? canonical : tbset,
                              canonical ? canonical : tbset,
                              static_tbset,
                              response->source_sha256, 0,
                              response, NULL);
out:
    if (result && !response->message[0]) {
        g_strlcpy(response->message, error[0] ? error : "unknown error",
                  sizeof(response->message));
    }
    if (snapshot) {
        unlink(snapshot);
    }
    g_free(snapshot);
    if (tbset) unlink(tbset);
    g_free(tbset);
    g_free(canonical);
    g_free(temporary_dir);
    return result;
}

static void job_free(LatcdJob *job)
{
    if (!job) {
        return;
    }
    if (job->snapshot) {
        unlink(job->snapshot);
    }
    if (job->tbset && !job->tbset_canonical) {
        unlink(job->tbset);
    }
    g_free(job->snapshot);
    g_free(job->tbset);
    g_clear_pointer(&job->effective.bytes, g_bytes_unref);
    g_clear_pointer(&job->single_evictions, g_array_unref);
    g_clear_pointer(&job->offline_plan, offline_plan_free);
    g_free(job);
}

static int cache_contains(const LatcdConfig *config, const uint8_t digest[32])
{
    char hex[65];
    digest_hex(digest, hex);
    LatcdCurrentManifest manifest = {0};
    pthread_mutex_lock(&cache_lock);
    int valid = !current_manifest_read(config, hex, &manifest);
    char *module = valid ? g_build_filename(config->cache_dir,
                                             manifest.module, NULL) : NULL;
    char *native = valid ? g_build_filename(config->cache_dir,
                                             manifest.native, NULL) : NULL;
    LatAotModuleInfoV2 info;
    valid = valid && cached_module_inspect(module, digest, &info) &&
            !access(native, R_OK);
    pthread_mutex_unlock(&cache_lock);
    g_free(native);
    g_free(module);
    current_manifest_clear(&manifest);
    return valid;
}

static int cache_contains_tbset(const LatcdConfig *config,
                                const uint8_t digest[32],
                                const char *tbset)
{
    LatTbKeySet requested = {0};
    LatTbKeySet published = {0};
    LatTbKeySet missing = {0};
    char error[128] = {0};
    char hex[65];
    digest_hex(digest, hex);
    LatcdCurrentManifest manifest = {0};
    int manifest_valid = !current_manifest_read(config, hex, &manifest) &&
                         *manifest.tbset;
    char *path = manifest_valid ?
        g_build_filename(config->cache_dir, manifest.tbset, NULL) : NULL;
    int valid = !lat_tb_key_set_read_file(tbset, digest, &requested,
                                           error, sizeof(error)) &&
                path && !lat_tb_key_set_read_file(path, digest, &published,
                                           error, sizeof(error)) &&
                !lat_tb_key_set_difference(&requested, &published, &missing,
                                            error, sizeof(error)) &&
                !missing.count;
    pthread_mutex_lock(&cache_lock);
    char *module_path = manifest_valid ? g_build_filename(
        config->cache_dir, manifest.module, NULL) : NULL;
    char *native_path = manifest_valid ? g_build_filename(
        config->cache_dir, manifest.native, NULL) : NULL;
    LatAotModuleInfoV2 info;
    valid = valid && cached_module_inspect(module_path, digest, &info) &&
            !access(native_path, R_OK);
    pthread_mutex_unlock(&cache_lock);
    g_free(native_path);
    g_free(module_path);
    lat_tb_key_set_destroy(&requested);
    lat_tb_key_set_destroy(&published);
    lat_tb_key_set_destroy(&missing);
    current_manifest_clear(&manifest);
    g_free(path);
    return valid;
}

static guint64 *session_key_new(uint64_t id)
{
    guint64 *key = g_new(guint64, 1);
    *key = id;
    return key;
}

static void session_free(gpointer opaque)
{
    LatcdSession *session = opaque;
    if (!session) return;
    g_hash_table_destroy(session->participants);
    g_hash_table_destroy(session->sources);
    g_hash_table_destroy(session->cold_paths);
    g_free(session);
}

static uint64_t session_participant_count_locked(const LatcdService *service)
{
    uint64_t count = 0;
    GHashTableIter iterator;
    gpointer value;

    if (!service->sessions) return 0;
    g_hash_table_iter_init(&iterator, service->sessions);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdSession *session = value;
        if (!session->closed) {
            count += g_hash_table_size(session->participants);
        }
    }
    return count;
}

static uint64_t single_generation_complete_count_locked(
    const LatcdService *service)
{
    uint64_t count = 0;
    GHashTableIter iterator;
    gpointer value;
    if (!service->source_states) return 0;
    g_hash_table_iter_init(&iterator, service->source_states);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdSourceState *state = value;
        count += state->single_generation_complete;
    }
    return count;
}

static void write_stats_locked(LatcdService *service)
{
    if (!service->config->stats_path) {
        return;
    }
    char *temporary = g_strdup_printf("%s.tmp.%ld",
        service->config->stats_path, (long)getpid());
    char contents[2048];
    int length = snprintf(contents, sizeof(contents),
        "{\"requests\":%" PRIu64 ",\"queued\":%" PRIu64
        ",\"deduplicated\":%" PRIu64 ",\"cache_hits\":%" PRIu64
        ",\"compiled\":%" PRIu64 ",\"failed\":%" PRIu64
        ",\"negative_hits\":%" PRIu64 ",\"queue_full\":%" PRIu64
        ",\"queue_depth\":%u,\"queue_bytes\":%" PRIu64
        ",\"active_jobs\":%u,\"running_sources\":%u,\"workers\":%u"
        ",\"source_snapshots\":%" PRIu64
        ",\"source_reuses\":%" PRIu64
        ",\"cold_path_marks\":%" PRIu64
        ",\"cold_path_failures\":%" PRIu64
        ",\"max_cache_bytes\":%" PRIu64
        ",\"session_attaches\":%" PRIu64
        ",\"session_heartbeats\":%" PRIu64
        ",\"session_detaches\":%" PRIu64
        ",\"session_leases_expired\":%" PRIu64
        ",\"session_close_events\":%" PRIu64
        ",\"sessions_active\":%" PRIu64
        ",\"sessions_closed\":%" PRIu64
        ",\"session_participants\":%" PRIu64
        ",\"deferred_sources\":%u"
        ",\"deferred_bytes\":%" PRIu64
        ",\"single_generation\":%u"
        ",\"single_generation_complete_sources\":%" PRIu64
        ",\"single_generation_ignored_requests\":%" PRIu64
        ",\"single_generation_ignored_keys\":%" PRIu64
        ",\"cache_owner_pid\":%ld}\n",
        service->requests, service->queued, service->deduplicated,
        service->cache_hits, service->compiled, service->failed,
        service->negative_hits, service->queue_full, service->queue->len,
        service->queued_bytes,
        g_hash_table_size(service->active),
        g_hash_table_size(service->running_sources), service->config->workers,
        service->source_snapshots, service->source_reuses,
        service->cold_path_marks, service->cold_path_failures,
        service->config->max_cache_bytes,
        service->session_attaches, service->session_heartbeats,
        service->session_detaches, service->session_leases_expired,
        service->session_close_events, service->sessions_active,
        service->sessions_closed,
        session_participant_count_locked(service),
        (service->deferred ? g_hash_table_size(service->deferred) : 0) +
        (service->cold_paths ? g_hash_table_size(service->cold_paths) : 0),
        service->deferred_bytes,
        service->single_generation,
        single_generation_complete_count_locked(service),
        service->single_generation_ignored_requests,
        service->single_generation_ignored_keys,
        (long)getpid());
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        ssize_t written = write(fd, contents, length);
        if (written == length) {
            close(fd);
            if (!rename(temporary, service->config->stats_path)) {
                g_free(temporary);
                return;
            }
        } else {
            close(fd);
        }
    }
    unlink(temporary);
    g_free(temporary);
}

static uint64_t job_work_score(const LatcdJob *job)
{
    uint64_t work = job->source_size;
    struct stat tbset_status;
    if (job->tbset && !stat(job->tbset, &tbset_status) &&
        tbset_status.st_size > 0) {
        work = MAX(work, (uint64_t)tbset_status.st_size);
    }
    return work ? work : 1;
}

static bool dominated_by_running_job_locked(LatcdService *service,
                                             const LatcdJob *candidate,
                                             uint64_t candidate_work,
                                             bool *defer_shard_memory)
{
    GHashTableIter iterator;
    gpointer value;
    bool dominated = false;
    bool early_peer = service->config->offline_lookahead &&
        candidate->single_static_requests &&
        candidate->priority == LATCD_PRIORITY_OFFLINE_HEAVY;
    g_hash_table_iter_init(&iterator, service->active);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdJob *job = value;
        if (job == candidate || !job->running) continue;
        uint64_t running_work = job->work_score ?
            job->work_score : job_work_score(job);
        bool dominates = running_work / LATCD_DOMINANT_WORK_RATIO >= candidate_work;
        dominated |= dominates;
        if ((dominates || early_peer) &&
            (job->shard_schedule == LATCD_SHARDS_OVERLAP ||
             job->shard_schedule == LATCD_SHARDS_ORDERED)) {
            *defer_shard_memory = true;
            if (dominated) break;
        }
    }
    return dominated;
}

static gint deferred_job_compare(gconstpointer left, gconstpointer right)
{
    const LatcdJob *a = *(LatcdJob * const *)left;
    const LatcdJob *b = *(LatcdJob * const *)right;
    if (a->priority != b->priority) {
        return a->priority > b->priority ? -1 : 1;
    }
    uint64_t a_work = job_work_score(a);
    uint64_t b_work = job_work_score(b);
    if (a_work != b_work) return a_work > b_work ? -1 : 1;
    if (a->sequence == b->sequence) return 0;
    return a->sequence < b->sequence ? -1 : 1;
}

typedef struct LatcdPeerSummary {
    uint64_t runner_up;
    guint count;
} LatcdPeerSummary;

static void ready_peer_summary_locked(LatcdService *service,
                                      const LatcdJob *best, int64_t now,
                                      LatcdPeerSummary *summary)
{
    memset(summary, 0, sizeof(*summary));
    for (guint i = 0; i < service->queue->len; i++) {
        LatcdJob *job = g_ptr_array_index(service->queue, i);
        if (job == best ||
            (!service->config->flush_only && !job->batch) ||
            job->priority != best->priority ||
            g_hash_table_contains(service->running_sources, job->source_key) ||
            (!service->stopping && job->ready_at_us > now)) {
            continue;
        }
        summary->count++;
        summary->runner_up = MAX(summary->runner_up, job_work_score(job));
    }
    if (!service->deferred) return;
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->deferred);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdJob *job = value;
        if (job == best || job->priority != best->priority ||
            (!service->config->flush_only && !job->batch) ||
            job->ready_at_us != 0 ||
            g_hash_table_contains(service->running_sources, job->source_key)) {
            continue;
        }
        summary->count++;
        summary->runner_up = MAX(summary->runner_up, job_work_score(job));
    }
}

static uint32_t running_compiler_threads_locked(LatcdService *service)
{
    uint32_t threads = service->offline_cfg_threads;
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->active);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdJob *job = value;
        if (job->running) {
            threads += job->compiler_threads + (job->shard_schedule == LATCD_SHARDS_OVERLAP);
        }
    }
    return threads;
}

static uint64_t exclusive_work_threshold(void)
{
    const char *text = getenv("LATCD_EXCLUSIVE_WORK_BYTES");
    if (!text || !*text) return LATCD_EXCLUSIVE_DEFAULT_BYTES;
    char *end = NULL;
    errno = 0;
    guint64 value = g_ascii_strtoull(text, &end, 0);
    if (errno || !end || *end || !value) return LATCD_EXCLUSIVE_DEFAULT_BYTES;
    return value;
}

static LatcdJob *select_queue_candidate_locked(LatcdService *service,
                                                int64_t now,
                                                LatcdJob *skip,
                                                guint *selected,
                                                uint64_t *selected_work,
                                                int64_t *next_ready_at_us)
{
    LatcdJob *best = NULL;
    *selected = 0;
    *selected_work = 0;
    for (guint i = 0; i < service->queue->len; i++) {
        LatcdJob *candidate = g_ptr_array_index(service->queue, i);
        if (candidate == skip ||
            (service->exclusive_worker != UINT32_MAX && !candidate->exclusive)) {
            continue;
        }
        if (g_hash_table_contains(service->running_sources,
                                  candidate->source_key)) {
            continue;
        }
        if (!service->stopping && candidate->ready_at_us > now) {
            if (!*next_ready_at_us ||
                candidate->ready_at_us < *next_ready_at_us) {
                *next_ready_at_us = candidate->ready_at_us;
            }
            continue;
        }
        uint64_t candidate_work = job_work_score(candidate);
        bool preferred = !best;
        if (best && candidate->priority != best->priority) {
            preferred = candidate->priority > best->priority;
        } else if (best) {
            bool candidate_batch = service->config->flush_only ||
                                   candidate->batch;
            bool best_batch = service->config->flush_only || best->batch;
            if (candidate_batch != best_batch) {
                /* Interactive requests stay responsive behind closed batches. */
                preferred = !candidate_batch;
            } else if (candidate_batch && candidate_work != *selected_work) {
                /* Largest-known-work first reduces the batch makespan tail. */
                preferred = candidate_work > *selected_work;
            } else {
                preferred = candidate->sequence < best->sequence;
            }
        }
        if (preferred) {
            *selected = i;
            best = candidate;
            *selected_work = candidate_work;
        }
    }
    return best;
}

static LatcdJob *queue_take_next_locked(LatcdService *service,
                                        uint32_t worker_index,
                                        int64_t *next_ready_at_us)
{
    *next_ready_at_us = 0;
    if (!service->queue->len) {
        return NULL;
    }
    if (service->exclusive_worker != UINT32_MAX &&
        service->exclusive_worker != worker_index) {
        return NULL;
    }
    int64_t now = g_get_monotonic_time();
    guint selected = 0;
    uint64_t best_work = 0;
    LatcdJob *best = select_queue_candidate_locked(
        service, now, NULL, &selected, &best_work, next_ready_at_us);
    if (!best) {
        return NULL;
    }
    bool closed_batch = service->config->flush_only || best->batch;
    LatcdPeerSummary peers;
    ready_peer_summary_locked(service, best, now, &peers);
    guint pending_tail_count = peers.count;
    bool exclusive = service->exclusive_worker != UINT32_MAX;
    if (!exclusive && closed_batch) {
        bool configured_exclusive = best_work >= exclusive_work_threshold() &&
            (peers.runner_up == 0 ||
             best_work / LATCD_EXCLUSIVE_WORK_RATIO >= peers.runner_up);
        exclusive = configured_exclusive;
    }
    uint32_t running_threads = running_compiler_threads_locked(service);
    uint32_t online = online_cpu_count();
    if (running_threads >= online) return NULL;
    const char *static_group_boost = getenv("LATCD_STATIC_GROUP_BOOST");
    uint32_t compiler_threads = compiler_thread_count(service->config,
                                                       best->tbset);
    LatcdShardSchedule shard_schedule = LATCD_SHARDS_DEFAULT;
    if (closed_batch && pending_tail_count == 0 && running_threads == 0) {
        compiler_threads = MIN(online, 8u);
    } else if (service->config->flush_only && best->static_group_ready &&
               service->config->workers == 3 && !exclusive && !running_threads &&
               online >= LATCD_STATIC_GROUP_BOOST_THREADS + 2 * LATCD_COMPETING_THREADS &&
               pending_tail_count >= 2 && peers.runner_up &&
               best_work / LATCD_DOMINANT_WORK_RATIO >= peers.runner_up &&
               (!static_group_boost || !strcmp(static_group_boost, "1"))) {
        compiler_threads = MAX(compiler_threads, LATCD_STATIC_GROUP_BOOST_THREADS);
        /* Keep the same translation width and room for both competing jobs. */
        const LatcdOfflinePlan *plan = service->offline_plan;
        if (online > compiler_threads + 2 * LATCD_COMPETING_THREADS &&
            offline_plan_matches_job(plan, best) && plan->raw_identity.st_size >=
                (off_t)(sizeof(LatTbKeyFileHeader) +
                        LATCD_OFFLINE_SHARD_OVERLAP_MIN_KEYS * sizeof(LatTbKey)) &&
            g_strcmp0(getenv("LATCD_SINGLE_GEN_DIRECT_PACK"), "0")) {
            shard_schedule = g_strcmp0(getenv("LATCD_OFFLINE_SHARD_EXPORT_OVERLAP"), "0") ?
                LATCD_SHARDS_OVERLAP : LATCD_SHARDS_ORDERED;
        }
    }
    bool defer_shard_memory = false;
    bool competing = dominated_by_running_job_locked(service, best, best_work,
                                                      &defer_shard_memory);
    /* Both native shards and the RAM link object use the compiler inode's
     * slot. Keep it free while the dominant job prepares its shard plan. */
    if (defer_shard_memory && service->config->flush_only &&
        best->single_static_requests &&
        g_strcmp0(getenv("LATCD_OFFLINE_NATIVE_SLOT_PRIORITY"), "0")) {
        shard_schedule = LATCD_SHARDS_DEFER_MEMORY;
    }
    if (competing) compiler_threads = MIN(compiler_threads, LATCD_COMPETING_THREADS);
    compiler_threads = MIN(compiler_threads, online - running_threads);
    if (getenv("LATCD_COMPILE_TIMING")) {
        fprintf(stderr,
                "latcd: timing scheduler decision source=%s"
                " pending_tail=%u running_threads=%u online=%u"
                " compiler_threads=%u\n",
                best->source_key, pending_tail_count, running_threads,
                online, compiler_threads);
        if (shard_schedule == LATCD_SHARDS_OVERLAP) {
            fprintf(stderr, "latcd: shard export slot source=%s translation_threads=%u\n",
                    best->source_key, compiler_threads);
        } else if (shard_schedule == LATCD_SHARDS_DEFER_MEMORY) {
            fprintf(stderr, "latcd: native shard memory deferred source=%s reason=%s\n",
                    best->source_key, best->priority == LATCD_PRIORITY_OFFLINE_HEAVY ?
                    "offline_heavy_peer" : "dominant_job");
        }
    }
    g_ptr_array_remove_index(service->queue, selected);
    service->queued_bytes -= best->source_size;
    best->work_score = best_work;
    best->exclusive = exclusive;
    best->compiler_threads = compiler_threads;
    best->shard_schedule = shard_schedule;
    best->competing = competing;
    if (exclusive) service->exclusive_worker = worker_index;
    g_hash_table_add(service->running_sources,
                     g_strdup(best->source_key));
    best->running = true;
    return best;
}

static void negative_record_locked(LatcdService *service, const char *key,
                                   int status)
{
    LatcdNegativeEntry *entry = g_hash_table_lookup(service->negative, key);
    if (!entry) {
        if (g_hash_table_size(service->negative) >=
            service->config->max_negative) {
            GHashTableIter iterator;
            gpointer old_key;
            g_hash_table_iter_init(&iterator, service->negative);
            if (g_hash_table_iter_next(&iterator, &old_key, NULL)) {
                g_hash_table_iter_remove(&iterator);
            }
        }
        entry = g_new0(LatcdNegativeEntry, 1);
        g_hash_table_insert(service->negative, g_strdup(key), entry);
    }
    entry->failures++;
    entry->status = status;
    uint32_t shift = entry->failures > 6 ? 6 : entry->failures - 1;
    entry->retry_at_us = g_get_monotonic_time() +
        (int64_t)service->config->negative_ms * 1000 * (UINT64_C(1) << shift);
}

static void journal_receipt_admission_failed_locked(LatcdService *service,
                                                    const LatcdJob *job)
{
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->journal_receipts);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdJournalReceiptState *receipt = value;
        if (!memcmp(receipt->source_sha256, job->digest,
                    sizeof(receipt->source_sha256)))
            g_hash_table_iter_remove(&iterator);
    }
}

static void mark_job_failed_locked(LatcdService *service, const LatcdJob *job)
{
    if (job->static_tbset) {
        LatcdStaticBarrier *barrier = g_hash_table_lookup(
            service->static_barriers, job->key);
        if (barrier) barrier->failed = true;
        return;
    }
    /* Static failures are scoped by first_sequence in their own barrier. */
    LatcdSourceState *state = source_state_locked(service, job->source_key);
    state->failed_sequence = MAX(state->failed_sequence, job->accepted_sequence);
}

static void mark_single_evictions_locked(LatcdService *service, const GArray *evictions)
{
    if (!evictions) return;
    for (guint i = 0; i < evictions->len; i++) {
        const LatcdSingleEviction *eviction = &g_array_index(evictions, LatcdSingleEviction, i);
        LatcdSourceState *state = g_hash_table_lookup(service->source_states, eviction->source);
        if (!state || !state->single_generation_complete ||
            state->single_generation_sequence != eviction->sequence) continue;
        *state = (LatcdSourceState){
            .failed_sequence = eviction->sequence,
            .single_generation_needs_configured_request = true,
            .single_generation_evicted = true,
        };
    }
}

static void *compiler_worker(void *opaque)
{
    LatcdWorker *worker = opaque;
    LatcdService *service = worker->service;
    for (;;) {
        pthread_mutex_lock(&service->lock);
        LatcdJob *job = NULL;
        while (!job) {
            if (service->stopping && !service->queue->len) {
                pthread_mutex_unlock(&service->lock);
                return NULL;
            }
            int64_t next_ready_at_us = 0;
            job = queue_take_next_locked(service, worker->index,
                                         &next_ready_at_us);
            if (!job) {
                if (next_ready_at_us) {
                    int64_t wait_us = next_ready_at_us -
                                      g_get_monotonic_time();
                    if (wait_us < 0) wait_us = 0;
                    struct timespec deadline;
                    clock_gettime(CLOCK_REALTIME, &deadline);
                    deadline.tv_sec += wait_us / 1000000;
                    deadline.tv_nsec += (wait_us % 1000000) * 1000;
                    if (deadline.tv_nsec >= 1000000000) {
                        deadline.tv_sec++;
                        deadline.tv_nsec -= 1000000000;
                    }
                    pthread_cond_timedwait(&service->ready, &service->lock,
                                           &deadline);
                } else {
                    pthread_cond_wait(&service->ready, &service->lock);
                }
            }
        }
        write_stats_locked(service);
        job->compile_sequence = job->accepted_sequence;
        LatcdOfflinePlan *plan = service->offline_plan;
        if (offline_plan_matches_job(plan, job)) {
            service->offline_plan = NULL;
            job->offline_plan = plan;
        }
        if (service->single_generation) {
            LatcdSourceState *single_state = source_state_locked(
                service, job->source_key);
            if (!single_state->single_generation_frozen &&
                !single_state->single_generation_complete) {
                single_state->single_generation_frozen = true;
                single_state->single_generation_sequence = job->compile_sequence;
                if (compile_timing_enabled()) {
                    fprintf(stderr,
                            "latcd: timing single_generation event=freeze"
                            " source=%s sequence=%" PRIu64 "\n",
                            job->source_key, job->compile_sequence);
                }
            }
        }
        job->run_started_at_us = g_get_monotonic_time();
        job->pipeline_runs++;
        if (!job->request_arrived_at_us) {
            job->request_arrived_at_us = job->batch_started_at_us ?
                job->batch_started_at_us : job->run_started_at_us;
        }
        if (!job->eligible_at_us || job->eligible_at_us == INT64_MAX) {
            job->eligible_at_us = job->run_started_at_us;
        }
        if (compile_timing_enabled()) {
            int64_t queue_wait_ms = job->run_started_at_us > job->eligible_at_us ?
                (job->run_started_at_us - job->eligible_at_us) / 1000 : 0;
            fprintf(stderr,
                    "latcd: timing scheduler event=start source=%s worker=%u"
                    " batch=%u exclusive=%u work_score=%" PRIu64
                    " queue_wait_ms=%" PRIi64
                    "\n",
                    job->source_key, worker->index, job->batch, job->exclusive,
                    job->work_score, queue_wait_ms);
        }
        pthread_mutex_unlock(&service->lock);
        LatcdResponseV2 response = {
            .magic = LATCD_RESPONSE_MAGIC,
            .version = LATCD_PROTOCOL_VERSION,
            .size = sizeof(response),
        };
        char error[sizeof(response.message)] = {0};
        char *canonical = NULL;
        char *stable_tbset = NULL;
        char *compile_delta = NULL;
        bool has_base = false;
        bool delta_empty = false;
        bool incremental_job = false;
        bool covered_job = false;
        int64_t compile_keys = -1;
        int64_t delta_keys = -1;
        int result = job->tbset && !job->tbset_canonical &&
            !job->static_tbset && merge_tbset(
            service->config, job->digest, job->tbset, &canonical, NULL,
            error, sizeof(error));
        if (!result && job->static_tbset) {
            result = prepare_static_tbset(service->config, job->digest,
                                           job->tbset, &stable_tbset,
                                           error, sizeof(error));
        }
        if (!result && job->tbset_canonical) {
            int tbset_fd = open(job->tbset,
                                  O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            char *temporary_dir = g_build_filename(
                service->config->cache_dir, ".tmp", NULL);
            if (tbset_fd < 0) {
                result = fail(error, sizeof(error),
                              "cannot open canonical TB set: %s",
                              strerror(errno));
            } else {
                result = snapshot_tbset(
                    tbset_fd, job->snapshot, temporary_dir, job->digest, job->pe32, NULL,
                    NULL, &stable_tbset, error, sizeof(error));
            }
            if (tbset_fd >= 0) close(tbset_fd);
            g_free(temporary_dir);
            if (!result && !job->effective.bytes) {
                char *complete = NULL;
                result = prepare_static_tbset(service->config, job->digest,
                                               stable_tbset, &complete,
                                               error, sizeof(error));
                if (!result) {
                    unlink(stable_tbset);
                    g_free(stable_tbset);
                    stable_tbset = complete;
                }
            }
        }
        const char *compile_tbset = job->tbset_canonical || job->static_tbset ?
                                    stable_tbset :
                                    (canonical ? canonical : job->tbset);
        if (!result && compile_tbset && !job->static_tbset && !job->effective.bytes) {
            result = prepare_compile_delta(service->config, job->digest,
                                           compile_tbset, &compile_delta,
                                           &has_base, &delta_empty,
                                           error, sizeof(error));
                /*
                 * A published TB set only describes key coverage.  It must
                 * not suppress recompilation when its current module was
                 * removed, corrupted, or built by another code generator.
                 */
                if (!result && delta_empty) {
                    pthread_mutex_lock(&cache_lock);
                    bool manifest_valid = persisted_manifest_valid(
                        service->config, job->source_key, job->digest);
                    pthread_mutex_unlock(&cache_lock);
                    if (!manifest_valid) {
                        delta_empty = false;
                    }
                }
        }
        incremental_job = has_base && !delta_empty;
        covered_job = delta_empty;
        if (getenv("LATCD_COMPILE_TIMING")) {
            uint64_t measured = tbset_record_count(
                compile_tbset, job->digest);
            compile_keys = measured == UINT64_MAX ? -1 : (int64_t)measured;
            measured = tbset_record_count(compile_delta, job->digest);
            delta_keys = measured == UINT64_MAX ? -1 : (int64_t)measured;
        }
        job->publish_started_at_us = g_get_monotonic_time();
        if (!result && !delta_empty) {
            result = publish_snapshot(service->config, worker->index,
                                      job->snapshot,
                                      compile_delta ? compile_delta :
                                      compile_tbset,
                                      compile_tbset, job->static_tbset,
                                      job->digest,
                                      job->compile_sequence, &response, job);
        } else if (!result) {
            int publish_result = publish_covered_tbset(
                service->config, compile_tbset, job->digest,
                job->compile_sequence, &response);
            if (publish_result > 0) {
                job->covered_fallbacks++;
                result = publish_snapshot(
                    service->config, worker->index, job->snapshot,
                    compile_tbset, compile_tbset, job->static_tbset,
                    job->digest,
                    job->compile_sequence, &response, job);
            } else {
                result = publish_result;
            }
        }
        job->publish_finished_at_us = g_get_monotonic_time();
        job->finished_at_us = job->publish_finished_at_us;
        if (result && response.status == LATCD_STATUS_OK) {
            response.status = LATCD_STATUS_BAD_REQUEST;
            g_strlcpy(response.message, error, sizeof(response.message));
        }
        g_free(canonical);
        if (compile_delta) unlink(compile_delta);
        g_free(compile_delta);
        if (stable_tbset) unlink(stable_tbset);
        g_free(stable_tbset);
        if (compile_timing_enabled()) {
            const char *mode = job->static_tbset ? "static" :
                (covered_job ? "covered" :
                 (incremental_job ? "incremental" : "initial"));
            if (covered_job) {
                job->zero_delta_runs++;
            } else if (incremental_job) {
                job->incremental_runs++;
            } else {
                job->initial_runs++;
            }
            uint64_t reported_published_sequence = result ? 0 :
                (job->dirty ? job->compile_sequence : job->accepted_sequence);
            fprintf(stderr,
                    "latcd: timing job source=%s mode=%s status=%s "
                    "wall_ms=%" PRIi64 " accepted_sequence=%" PRIu64
                    " compile_sequence=%" PRIu64
                    " published_sequence=%" PRIu64
                    " input_keys=%" PRIi64 " delta_keys=%" PRIi64
                    " source_bytes=%" PRIu64 " batch=%u exclusive=%u"
                    " work_score=%" PRIu64
                    " arrival_us=%" PRIi64 " eligible_us=%" PRIi64
                    " run_start_us=%" PRIi64 " publish_start_us=%" PRIi64
                    " publish_finish_us=%" PRIi64 " finished_us=%" PRIi64
                    " request_to_run_ms=%" PRIi64
                    " queue_wait_ms=%" PRIi64 " run_ms=%" PRIi64
                    " publish_ms=%" PRIi64 " total_ms=%" PRIi64
                    " pipeline_runs=%" PRIu64 " initial_runs=%" PRIu64
                    " incremental_runs=%" PRIu64 " zero_delta_runs=%" PRIu64
                    " compiler_attempts=%" PRIu64
                    " compile_retries=%" PRIu64
                    " full_fallbacks=%" PRIu64
                    " covered_fallbacks=%" PRIu64
                    " dirty_merges=%" PRIu64
                    " dirty_requeues=%" PRIu64 "\n",
                    job->source_key, mode, result ? "failed" : "ok",
                    (job->finished_at_us - job->run_started_at_us) / 1000,
                    job->accepted_sequence, job->compile_sequence,
                    reported_published_sequence, compile_keys, delta_keys,
                    job->source_size, job->batch, job->exclusive,
                    job->work_score,
                    job->request_arrived_at_us, job->eligible_at_us,
                    job->run_started_at_us, job->publish_started_at_us,
                    job->publish_finished_at_us, job->finished_at_us,
                    job->run_started_at_us > job->request_arrived_at_us ?
                        (job->run_started_at_us - job->request_arrived_at_us) / 1000 : 0,
                    job->run_started_at_us > job->eligible_at_us ?
                        (job->run_started_at_us - job->eligible_at_us) / 1000 : 0,
                    (job->finished_at_us - job->run_started_at_us) / 1000,
                    (job->publish_finished_at_us - job->publish_started_at_us) / 1000,
                    job->finished_at_us > job->request_arrived_at_us ?
                        (job->finished_at_us - job->request_arrived_at_us) / 1000 : 0,
                    job->pipeline_runs, job->initial_runs,
                    job->incremental_runs, job->zero_delta_runs,
                    job->compiler_attempts,
                    job->compile_retries, job->full_fallbacks,
                    job->covered_fallbacks, job->dirty_merges,
                    job->dirty_requeues);
        }

        pthread_mutex_lock(&service->lock);
        mark_single_evictions_locked(service, job->single_evictions);
        g_hash_table_remove(service->running_sources, job->source_key);
        LatcdSourceState *source_state = source_state_locked(
            service, job->source_key);
        if (job->static_tbset) {
            if (!result) {
                g_hash_table_remove(service->static_barriers, job->key);
            }
        }
        if (!result) {
            service->compiled++;
            uint64_t published_sequence = job->dirty ?
                job->compile_sequence : job->accepted_sequence;
            if (!job->static_tbset &&
                published_sequence > source_state->published_sequence) {
                source_state->published_sequence = published_sequence;
            }
            if (service->single_generation) {
                source_state->single_generation_frozen = false;
                source_state->single_generation_complete = true;
                source_state->single_generation_sequence = published_sequence;
                if (job->effective.bytes) finish_single_publication(service->config, job);
                if (compile_timing_enabled()) {
                    fprintf(stderr,
                            "latcd: timing single_generation event=complete"
                            " source=%s sequence=%" PRIu64 "\n",
                            job->source_key, published_sequence);
                }
            }
            if (!job->static_tbset &&
                source_state->failed_sequence <= published_sequence) {
                source_state->failed_sequence = 0;
            }
            if (job->flush_sequence <= published_sequence) {
                job->flush_sequence = 0;
            }
            g_hash_table_remove(service->negative, job->key);
        } else {
            service->failed++;
            if (service->single_generation) {
                source_state->single_generation_frozen = false;
                source_state->single_generation_sequence = 0;
            }
            /* This failed job is removed, including requests accepted while
             * it was running. None can wait for a nonexistent retry job. */
            journal_receipt_admission_failed_locked(service, job);
            mark_job_failed_locked(service, job);
            negative_record_locked(service, job->key, response.status);
            fprintf(stderr, "latcd: job %s failed status=%d: %s\n",
                    job->key, response.status,
                    response.message[0] ? response.message : "unknown error");
        }
        if (!result && job->tbset_canonical && job->dirty &&
            !service->single_generation) {
            job->running = false;
            job->dirty = false;
            job->dirty_requeues++;
            job->sequence = service->next_sequence++;
            int64_t now = g_get_monotonic_time();
            if (job->flush_sequence > job->compile_sequence) {
                job->ready_at_us = 0;
            }
            job->eligible_at_us = job->ready_at_us > now ?
                                  job->ready_at_us : now;
            g_ptr_array_add(service->queue, job);
            service->queued_bytes += job->source_size;
            service->queued++;
            write_stats_locked(service);
            pthread_cond_broadcast(&service->ready);
            pthread_mutex_unlock(&service->lock);
            continue;
        }
        if (job->exclusive) {
            job->exclusive = false;
            service->exclusive_worker = UINT32_MAX;
        }
        g_hash_table_remove(service->active, job->key);
        write_stats_locked(service);
        pthread_cond_broadcast(&service->ready);
        pthread_mutex_unlock(&service->lock);
        job_free(job);
    }
    return NULL;
}

static void response_init(LatcdResponseV2 *response, uint64_t request_id)
{
    memset(response, 0, sizeof(*response));
    response->magic = LATCD_RESPONSE_MAGIC;
    response->version = LATCD_PROTOCOL_VERSION;
    response->size = sizeof(*response);
    response->request_id = request_id;
}

static bool session_make_room_locked(LatcdService *service)
{
    if (g_hash_table_size(service->sessions) < LATCD_MAX_SESSIONS) {
        return true;
    }
    GHashTableIter iterator;
    gpointer key = NULL, value = NULL;
    gpointer oldest_key = NULL;
    LatcdSession *oldest = NULL;
    g_hash_table_iter_init(&iterator, service->sessions);
    while (g_hash_table_iter_next(&iterator, &key, &value)) {
        LatcdSession *session = value;
        if (session->closed &&
            (!oldest || session->closed_at_us < oldest->closed_at_us)) {
            oldest_key = key;
            oldest = session;
        }
    }
    if (!oldest) return false;
    g_hash_table_remove(service->sessions, oldest_key);
    return true;
}

static LatcdSession *session_lookup_locked(LatcdService *service, uint64_t id)
{
    guint64 key = id;
    return g_hash_table_lookup(service->sessions, &key);
}

static LatcdSession *session_get_or_create_locked(LatcdService *service,
                                                   uint64_t id,
                                                   int64_t now)
{
    LatcdSession *session = session_lookup_locked(service, id);
    if (!session) {
        if (!session_make_room_locked(service)) return NULL;
        session = g_new0(LatcdSession, 1);
        session->participants = g_hash_table_new_full(
            g_int64_hash, g_int64_equal, g_free, g_free);
        session->sources = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free, NULL);
        session->cold_paths = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                     g_free, NULL);
        session->empty_since_us = now;
        g_hash_table_insert(service->sessions, session_key_new(id), session);
        service->sessions_active++;
    }
    return session;
}

static LatcdSessionParticipant *session_participant_lookup_locked(
    LatcdSession *session, uint64_t id)
{
    guint64 key = id;
    return g_hash_table_lookup(session->participants, &key);
}

static bool session_participant_add_locked(LatcdSession *session, uint64_t id,
                                            int64_t now)
{
    if (g_hash_table_size(session->participants) >=
        LATCD_MAX_SESSION_PARTICIPANTS) {
        return false;
    }
    LatcdSessionParticipant *participant = g_new0(LatcdSessionParticipant, 1);
    participant->last_seen_us = now;
    g_hash_table_insert(session->participants, session_key_new(id), participant);
    return true;
}

static void session_note_empty_locked(LatcdSession *session, int64_t now)
{
    if (!g_hash_table_size(session->participants) && !session->empty_since_us) {
        session->empty_since_us = now;
    }
}

static void session_note_source_locked(LatcdSession *session,
                                       const char *source_key)
{
    if (!g_hash_table_contains(session->sources, source_key)) {
        g_hash_table_add(session->sources, g_strdup(source_key));
    }
}

static void mark_deferred_source_ready_locked(LatcdService *service,
                                              const char *source_key,
                                              uint64_t session_id)
{
    char key[130];
    snprintf(key, sizeof(key), "%s-tbset", source_key);
    LatcdJob *job = g_hash_table_lookup(service->deferred, key);
    if (job) {
        int64_t now = g_get_monotonic_time();
        if (job->ready_at_us != 0) job->eligible_at_us = now;
        job->ready_at_us = 0;
        if (compile_timing_enabled()) {
            fprintf(stderr,
                    "latcd: timing deferred event=ready source=%s "
                    "session=%016" PRIx64 " monotonic_us=%" PRIi64 "\n",
                    source_key, session_id, now);
        }
    }
}

static bool source_held_by_other_session_locked(LatcdService *service,
                                                 const char *source_key,
                                                 const LatcdSession *closing)
{
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->sessions);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdSession *session = value;
        if (session == closing || session->closed) continue;
        if (g_hash_table_contains(session->sources, source_key)) return true;
    }
    return false;
}

static void mark_session_sources_ready_locked(LatcdService *service,
                                              LatcdSession *session,
                                              uint64_t session_id)
{
    GHashTableIter iterator;
    gpointer source_key;
    g_hash_table_iter_init(&iterator, session->sources);
    while (g_hash_table_iter_next(&iterator, &source_key, NULL)) {
        if (source_held_by_other_session_locked(service, source_key, session)) {
            continue;
        }
        mark_deferred_source_ready_locked(service, source_key, session_id);
    }
}

static int service_session_request_locked(LatcdService *service,
                                          const LatcdRequestV2 *request,
                                          LatcdResponseV2 *response)
{
    response->request_id = request->request_id;
    if (!request->request_id || !request->sequence) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, "session and participant ids are required",
                  sizeof(response->message));
        return -1;
    }

    int64_t now = g_get_monotonic_time();
    LatcdSession *session = session_lookup_locked(service,
                                                  request->request_id);
    if (request->operation == LATCD_OP_SESSION_DETACH) {
        if (!session) {
            response->status = LATCD_STATUS_OK;
            g_strlcpy(response->message, "session absent",
                      sizeof(response->message));
            return 0;
        }
        if (!session->closed &&
            g_hash_table_remove(session->participants,
                                &(guint64){ request->sequence })) {
            session->detaches++;
            service->session_detaches++;
        }
        session_note_empty_locked(session, now);
        response->status = LATCD_STATUS_OK;
        response->accepted_sequence = g_hash_table_size(session->participants);
        response->published_sequence = session->closed;
        g_strlcpy(response->message, "session detached",
                  sizeof(response->message));
        if (compile_timing_enabled()) {
            fprintf(stderr,
                    "latcd: timing session event=detach session=%016" PRIx64
                    " participant=%016" PRIx64 " participants=%u"
                    " monotonic_us=%" PRIi64 "\n",
                    request->request_id, request->sequence,
                    g_hash_table_size(session->participants), now);
        }
        return 0;
    }

    bool attach = request->operation == LATCD_OP_SESSION_ATTACH;
    if (!attach && request->operation != LATCD_OP_SESSION_HEARTBEAT) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, "invalid session operation",
                  sizeof(response->message));
        return -1;
    }
    if (!session) {
        session = session_get_or_create_locked(service, request->request_id, now);
        if (!session) {
            response->status = LATCD_STATUS_QUEUE_FULL;
            g_strlcpy(response->message, "session capacity exhausted",
                      sizeof(response->message));
            return -1;
        }
    }
    if (session->closed) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, "session is already closed",
                  sizeof(response->message));
        return -1;
    }

    LatcdSessionParticipant *participant =
        session_participant_lookup_locked(session, request->sequence);
    if (!participant) {
        if (!session_participant_add_locked(session, request->sequence, now)) {
            response->status = LATCD_STATUS_QUEUE_FULL;
            g_strlcpy(response->message, "session participant capacity exhausted",
                      sizeof(response->message));
            return -1;
        }
    } else {
        participant->last_seen_us = now;
    }
    if (attach) {
        session->attaches++;
        service->session_attaches++;
    } else {
        session->heartbeats++;
        service->session_heartbeats++;
    }
    session->empty_since_us = 0;
    response->status = LATCD_STATUS_OK;
    response->accepted_sequence = g_hash_table_size(session->participants);
    response->published_sequence = session->closed;
    snprintf(response->message, sizeof(response->message),
             "session %s: participants=%u", attach ? "attached" : "refreshed",
             g_hash_table_size(session->participants));
    if (compile_timing_enabled()) {
        fprintf(stderr,
                "latcd: timing session event=%s session=%016" PRIx64
                " participant=%016" PRIx64 " participants=%u"
                " monotonic_us=%" PRIi64 "\n",
                attach ? "attach" : "heartbeat", request->request_id,
                request->sequence, g_hash_table_size(session->participants),
                now);
    }
    return 0;
}

static unsigned session_sweep_locked(LatcdService *service, int64_t now)
{
    uint32_t lease_ms = service->config->session_lease_ms ?
        service->config->session_lease_ms : LATCD_DEFAULT_SESSION_LEASE_MS;
    int64_t lease_us = (int64_t)lease_ms * 1000;
    int64_t close_us = (int64_t)service->config->session_close_ms * 1000;
    unsigned closed = 0;
    GHashTableIter sessions;
    gpointer session_key, value;

    g_hash_table_iter_init(&sessions, service->sessions);
    while (g_hash_table_iter_next(&sessions, &session_key, &value)) {
        LatcdSession *session = value;
        if (session->closed) continue;
        GHashTableIter participants;
        gpointer participant_value;
        g_hash_table_iter_init(&participants, session->participants);
        while (g_hash_table_iter_next(&participants, NULL, &participant_value)) {
            LatcdSessionParticipant *participant = participant_value;
            if (now - participant->last_seen_us >= lease_us) {
                g_hash_table_iter_remove(&participants);
                session->leases_expired++;
                service->session_leases_expired++;
            }
        }
        if (g_hash_table_size(session->participants)) {
            session->empty_since_us = 0;
            continue;
        }
        session_note_empty_locked(session, now);
        if (now - session->empty_since_us < close_us) continue;
        mark_session_sources_ready_locked(service, session,
                                          *(uint64_t *)session_key);
        session->closed = true;
        session->closed_at_us = now;
        service->sessions_active--;
        service->sessions_closed++;
        service->session_close_events++;
        closed++;
        if (compile_timing_enabled()) {
            fprintf(stderr,
                    "latcd: timing session event=close session=%016" PRIx64
                    " participants=0 close_delay_ms=%" PRIi64
                    " monotonic_us=%" PRIi64 "\n",
                    *(uint64_t *)session_key,
                    session->empty_since_us ?
                        (now - session->empty_since_us) / 1000 : 0,
                    now);
        }
    }
    if (closed) write_stats_locked(service);
    return closed;
}

static LatcdSourceState *source_state_locked(LatcdService *service,
                                             const char *source_key)
{
    LatcdSourceState *state = g_hash_table_lookup(service->source_states,
                                                   source_key);
    if (!state) {
        state = g_new0(LatcdSourceState, 1);
        g_hash_table_insert(service->source_states, g_strdup(source_key),
                            state);
    }
    return state;
}

static int hex_digest(const char text[64], uint8_t digest[32])
{
    for (size_t i = 0; i < 32; i++) {
        int high = g_ascii_xdigit_value(text[i * 2]);
        int low = g_ascii_xdigit_value(text[i * 2 + 1]);
        if (high < 0 || low < 0) return -1;
        digest[i] = (uint8_t)((high << 4) | low);
    }
    return 0;
}

static int persisted_manifest_valid(const LatcdConfig *config,
                                    const char source_key[65],
                                    const uint8_t digest[32])
{
    LatcdCurrentManifest manifest = {0};
    int valid = !current_manifest_read(config, source_key, &manifest);
    char *module = valid ? g_build_filename(config->cache_dir,
                                             manifest.module, NULL) : NULL;
    char *native = valid ? g_build_filename(config->cache_dir,
                                             manifest.native, NULL) : NULL;
    char *tbset = valid && *manifest.tbset ?
        g_build_filename(config->cache_dir, manifest.tbset, NULL) : NULL;
    LatAotModuleInfoV2 info;
    char native_error[128] = {0};
    valid = valid && cached_module_inspect(module, digest, &info) &&
            !native_manifest_valid(config, &manifest, native_error,
                                   sizeof(native_error)) &&
            (!*manifest.tbset || !access(tbset, R_OK));
    g_free(tbset);
    g_free(native);
    g_free(module);
    current_manifest_clear(&manifest);
    return valid;
}

static void load_persisted_source_states(LatcdService *service)
{
    char *directory = g_build_filename(service->config->cache_dir,
                                        ".tbsets", NULL);
    GDir *entries = g_dir_open(directory, 0, NULL);
    if (!entries) {
        g_free(directory);
        return;
    }
    const char *name;
    while ((name = g_dir_read_name(entries))) {
        if (strlen(name) != 70 || strcmp(name + 64, ".tbset")) continue;
        char source_key[65];
        memcpy(source_key, name, 64);
        source_key[64] = '\0';
        uint8_t digest[32];
        if (hex_digest(source_key, digest)) continue;
        char *known_path = g_build_filename(directory, name, NULL);
        LatcdCurrentManifest manifest = {0};
        int manifest_valid = !current_manifest_read(
            service->config, source_key, &manifest) && *manifest.tbset;
        char *published_path = manifest_valid ? g_build_filename(
            service->config->cache_dir, manifest.tbset, NULL) : NULL;
        LatTbKeySet known = {0};
        LatTbKeySet published = {0};
        LatTbKeySet missing = {0};
        char error[128] = {0};
        int known_valid = !lat_tb_key_set_read_file(
            known_path, digest, &known, error, sizeof(error));
        int fully_published = known_valid && published_path &&
            !lat_tb_key_set_read_file(published_path, digest, &published,
                                      error, sizeof(error)) &&
            !lat_tb_key_set_difference(&known, &published, &missing,
                                       error, sizeof(error)) &&
            !missing.count && persisted_manifest_valid(
                service->config, source_key, digest);
        if (known_valid) {
            LatcdSourceState *state = source_state_locked(service, source_key);
            state->accepted_sequence = known.sequence;
            state->runtime_accepted_sequence = known.sequence;
            if (fully_published) {
                state->published_sequence = known.sequence;
                if (service->single_generation) {
                    state->single_generation_complete = true;
                    state->single_generation_sequence = known.sequence;
                }
            }
            else state->failed_sequence = known.sequence;
            if (known.sequence > service->next_sequence) {
                service->next_sequence = known.sequence;
            }
        }
        lat_tb_key_set_destroy(&known);
        lat_tb_key_set_destroy(&published);
        lat_tb_key_set_destroy(&missing);
        current_manifest_clear(&manifest);
        g_free(published_path);
        g_free(known_path);
    }
    g_dir_close(entries);
    g_free(directory);
}

static void load_single_generation_currents(LatcdService *service)
{
    if (!service->single_generation) return;
    bool backfill = trusted_identities_enabled();
    uint8_t build[32];
    if (strlen(LATC_BUILD_ID) != 64 || hex_digest(LATC_BUILD_ID, build)) return;
    int directory = open(service->config->cache_dir,
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return;
    DIR *entries = fdopendir(directory);
    if (!entries) {
        close(directory);
        return;
    }
    LatAotExpectedV2 expected = {
        .available_features = LAT_AOT_FEATURE_LBT | LAT_AOT_FEATURE_LSX |
                              LAT_AOT_FEATURE_LASX,
    };
    expected_codegen_id(expected.codegen_id);
    const struct dirent *entry;
    while ((entry = readdir(entries))) {
        const char *name = entry->d_name;
        if (strlen(name) != 72 || strcmp(name + 64, ".current")) continue;
        if (hex_digest(name, expected.source_sha256)) continue;
        char source[65];
        digest_hex(expected.source_sha256, source);
        if (memcmp(source, name, 64)) continue;
        LatSingleCurrent current;
        if (lat_single_current_read(directory, expected.source_sha256, &current)) continue;
        LatcdSourceState *state = source_state_locked(service, source);
        /* Requests without an effective configuration cannot claim or replace v4. */
        state->single_generation_needs_configured_request = true;
        if (single_pending_present(service->config, source)) continue;
        if (memcmp(build, current.build_id, sizeof(build))) continue;
        int fd = lat_single_current_open_module(directory, expected.source_sha256, &current);
        if (fd < 0) continue;
        struct stat identity;
        bool have_identity = backfill && !fstat(fd, &identity);
        LatAotModuleInfoV2 info;
        LatTbKeySet requests = {0};
        int valid = !lat_aot_v2_module_inspect_single_fd(fd, &expected,
            current.module_sha256, current.config_sha256, current.sequence,
            &info, &requests, NULL, 0);
        if (valid && have_identity) {
            backfill_native_identity(service->config, &identity, fd, current.module_sha256);
        }
        close(fd);
        lat_tb_key_set_destroy(&requests);
        if (!valid) continue;
        state->single_generation_config_bound = true;
        memcpy(state->single_generation_config, current.config_sha256, 32);
        state->single_generation_complete = true;
        state->single_generation_sequence = current.sequence;
        state->published_sequence = current.sequence;
        state->accepted_sequence = current.sequence;
        state->runtime_accepted_sequence = current.sequence;
        state->failed_sequence = 0;
        service->next_sequence = MAX(service->next_sequence, current.sequence);
    }
    closedir(entries);
}

static int decode_single_config(const void *bytes, size_t size,
                                LatcdEffectiveConfig *effective,
                                char *error, size_t error_size)
{
    uint8_t build[32];
    if (strlen(LATC_BUILD_ID) != 64 || hex_digest(LATC_BUILD_ID, build)) {
        return fail(error, error_size, "invalid single-generation build identity");
    }
    LatTranslationConfig parsed;
    if (lat_translation_config_decode(bytes, size, build, &parsed, error, error_size)) {
        return -1;
    }
    if (!parsed.compatibility_complete || parsed.native_replay_domain ||
        parsed.guest_abi != LAT_CONFIG_ABI_X86_64 ||
        parsed.values[LAT_CONFIG_LEGACY_AOT] || parsed.values[LAT_CONFIG_PARALLEL] != 1) {
        return fail(error, error_size, "single-generation configuration is not an effective runner snapshot");
    }
    if (lat_translation_config_digest(&parsed, effective->digest, error, error_size)) {
        return -1;
    }
    effective->bytes = g_bytes_new(bytes, size);
    return 0;
}

static int prepare_deferred_config(const LatcdConfig *config, char *error, size_t size)
{
    uint8_t bytes[LATCD_JOURNAL_CONFIG_LIMIT], previous[LATCD_JOURNAL_CONFIG_LIMIT];
    ssize_t length = read_pe_config(config->deferred_config, bytes, sizeof(bytes));
    if (length < 0) {
        return fail(error, size, "cannot read deferred key configuration");
    }
    LatcdEffectiveConfig effective = {0};
    if (decode_single_config(bytes, length, &effective, error, size)) {
        return -1;
    }
    g_bytes_unref(effective.bytes);
    g_autofree char *path = g_build_filename(config->cache_dir, LATCD_DEFERRED_CONFIG, NULL);
    ssize_t saved = read_pe_config(path, previous, sizeof(previous));
    if (saved >= 0 || errno != ENOENT) {
        return saved == length && !memcmp(bytes, previous, length) ? 0 :
            fail(error, size, "deferred key cache is bound to a different configuration");
    }
    g_autofree char *tmp = g_build_filename(config->cache_dir, ".deferred-config-XXXXXX", NULL);
    int fd = g_mkstemp_full(tmp, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        return fail(error, size, "cannot stage deferred key configuration");
    }
    bool written = write(fd, bytes, length) == length && !fchmod(fd, 0400) && !fsync(fd);
    if (close(fd) || !written || rename(tmp, path)) {
        unlink(tmp);
        return fail(error, size, "cannot store deferred key configuration");
    }
    return sync_directory(config->cache_dir, error, size);
}

static int read_single_request_config(int fd, LatcdEffectiveConfig *effective,
                                      char *error, size_t error_size)
{
    uint8_t bytes[LAT_TRANSLATION_CONFIG_HEADER_SIZE +
        8 * (LAT_CONFIG_FIELD_COUNT + LAT_TRANSLATION_CONFIG_FEATURE_LIMIT)];
    const int required = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    struct stat st;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || (seals & required) != required || fstat(fd, &st) ||
        !S_ISREG(st.st_mode) || st.st_size < LAT_TRANSLATION_CONFIG_HEADER_SIZE ||
        st.st_size > (off_t)sizeof(bytes)) {
        return fail(error, error_size, "invalid or unsealed single-generation configuration");
    }
    ssize_t count;
    do {
        count = pread(fd, bytes, st.st_size, 0);
    } while (count < 0 && errno == EINTR);
    if (count != st.st_size) {
        return fail(error, error_size, "cannot read single-generation configuration identity");
    }
    return decode_single_config(bytes, count, effective, error, error_size);
}

static int open_effective_precompile_config(const char *path)
{
    char bytes[LAT_TRANSLATION_CONFIG_HEADER_SIZE +
        8 * (LAT_CONFIG_FIELD_COUNT + LAT_TRANSLATION_CONFIG_FEATURE_LIMIT)];
    char error[256] = {0};
    int input = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    struct stat st;
    ssize_t count = -1;
    if (input >= 0 && !fstat(input, &st) && S_ISREG(st.st_mode) &&
        st.st_size >= LAT_TRANSLATION_CONFIG_HEADER_SIZE &&
        st.st_size <= (off_t)sizeof(bytes)) {
        do {
            count = pread(input, bytes, st.st_size, 0);
        } while (count < 0 && errno == EINTR);
        if (count != st.st_size) count = -1;
    }
    if (input >= 0) close(input);
    int fd = count >= 0 ? memfd_create("lat-precompile-config",
                                         MFD_CLOEXEC | MFD_ALLOW_SEALING) : -1;
    LatcdEffectiveConfig effective = {0};
    if (fd < 0 || write_fd_all(fd, bytes, count, error, sizeof(error)) ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) ||
        read_single_request_config(fd, &effective, error, sizeof(error))) {
        fprintf(stderr, "latcd: %s\n", error[0] ? error :
                "cannot read or seal effective precompile configuration");
        if (fd >= 0) close(fd);
        return -1;
    }
    g_bytes_unref(effective.bytes);
    return fd;
}

/* Consult only the typed current. Do not use legacy module keys or the pending
 * canonical TBSET to decide whether a completed request has been published.
 * Only a genuinely absent current permits first-generation admission. */
static bool configured_current_reply(LatcdService *service, int tbset_fd, bool pe32,
                                       const LatcdEffectiveConfig *effective,
                                       LatcdResponseV2 *response)
{
    char *error = response->message;
    size_t error_size = sizeof(response->message);
    uint8_t build[32];
    const uint8_t *source = response->source_sha256;
    LatSingleCurrent current;
    int dir = open(service->config->cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    int result = dir < 0 ? -1 : lat_single_current_read(dir, source, &current);
    response->status = LATCD_STATUS_INVALID_MODULE;
    char source_hex[65];
    digest_hex(source, source_hex);
    if (single_pending_present(service->config, source_hex)) {
        if (dir >= 0) close(dir);
        fail(error, error_size, "single-generation publication is unresolved");
        return true;
    }
    if (result || hex_digest(LATC_BUILD_ID, build)) {
        if (dir >= 0) close(dir);
        fail(error, error_size, result == 1 ? "single-generation current is absent" :
                                               "invalid single-generation current");
        return result != 1;
    }
    LatTbKeySet requested = {0}, published = {0}, missing = {0};
    if (tbset_fd >= 0 && lat_tb_key_set_read_fd_mode(tbset_fd, source,
            source_key_flags(pe32), &requested, error, error_size)) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        close(dir);
        return true;
    }
    if (memcmp(current.build_id, build, sizeof(build)) ||
        memcmp(current.config_sha256, effective->digest, sizeof(effective->digest))) {
        fail(error, error_size, "single-generation build or configuration mismatch");
    } else {
        int module = lat_single_current_open_module(dir, source, &current);
        LatAotExpectedV2 expected = {
            .available_features = LAT_AOT_FEATURE_LBT | LAT_AOT_FEATURE_LSX | LAT_AOT_FEATURE_LASX,
        };
        memcpy(expected.source_sha256, source, sizeof(expected.source_sha256));
        expected_codegen_id(expected.codegen_id);
        LatAotModuleInfoV2 info;
        if (module < 0) {
            fail(error, error_size, "cannot open single-generation module: %s", strerror(errno));
        } else if (!lat_aot_v2_module_inspect_single_fd(module, &expected,
            current.module_sha256, current.config_sha256, current.sequence,
            &info, &published, error, error_size)) {
            if (source_key_flags(pe32) != lat_aot_module_tb_flags(info.note.module_flags)) {
                fail(error, error_size, "single-generation module source mode mismatch");
            } else if (tbset_fd < 0 || !lat_tb_key_set_difference(&requested, &published,
                                                         &missing, error, error_size)) {
                response->status = LATCD_STATUS_OK;
                if (!missing.count) {
                    response->accepted_sequence = current.sequence;
                    response->published_sequence = current.sequence;
                    g_strlcpy(error, "single-generation cache hit", error_size);
                    pthread_mutex_lock(&service->lock);
                    service->cache_hits++;
                    write_stats_locked(service);
                    pthread_mutex_unlock(&service->lock);
                } else {
                    g_strlcpy(error, "single generation complete: late keys left to JIT", error_size);
                }
            }
        }
        if (module >= 0) close(module);
    }
    close(dir);
    lat_tb_key_set_destroy(&missing);
    lat_tb_key_set_destroy(&published);
    lat_tb_key_set_destroy(&requested);
    return true;
}

static int configured_request_identity(LatcdService *service, int config_fd,
                                       LatcdEffectiveConfig *effective,
                                       LatcdResponseV2 *response)
{
    response->status = LATCD_STATUS_BAD_REQUEST;
    if (!service->single_generation) {
        return fail(response->message, sizeof(response->message),
                    "configured request requires single-generation service");
    }
    return read_single_request_config(config_fd, effective, response->message,
                                      sizeof(response->message));
}

static bool configured_current_request(LatcdService *service, int source_fd,
                                       int tbset_fd, int config_fd,
                                       LatcdResponseV2 *response)
{
    LatcdEffectiveConfig effective = {0};
    if (configured_request_identity(service, config_fd, &effective, response)) return true;
    bool answered = true;
    if (hash_source(source_fd, service->config->max_input, response->source_sha256,
                    false, response->message, sizeof(response->message))) {
        response->status = LATCD_STATUS_BAD_SOURCE;
    } else {
        answered = configured_current_reply(service, tbset_fd, false, &effective, response);
    }
    g_bytes_unref(effective.bytes);
    return answered;
}

static char *pin_source_snapshot(const char *snapshot, const char *directory)
{
    char *path = g_build_filename(directory, "source-reuse-XXXXXX", NULL);
    int fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0) close(fd);
    if (fd < 0 || unlink(path) || link(snapshot, path)) {
        g_free(path);
        return NULL;
    }
    return path;
}

static char *reuse_known_source(LatcdService *service, int source_fd,
                                int tbset_fd, const LatcdEffectiveConfig *effective,
                                const LatcdRequestV2 *request,
                                const char *temporary_dir,
                                uint8_t digest[32], struct stat *identity, bool *pe32)
{
    struct stat before, after, snapshot_before, snapshot_after;
    int flags = fcntl(source_fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY ||
        fstat(source_fd, &before) || !S_ISREG(before.st_mode) ||
        before.st_size < 0 ||
        (uint64_t)before.st_size > service->config->max_input) {
        return NULL;
    }
    char *path = NULL;
    bool snapshot_pe32 = false;
    bool offline_reused = false;
    int64_t started = g_get_monotonic_time();
    pthread_mutex_lock(&service->lock);
    LatcdOfflinePlan *offline = service->offline_plan;
    struct stat raw;
    if (offline && !offline->sequence && offline_plan_live(offline) &&
        request->operation == LATCD_OP_SUBMIT_SINGLE_STATIC_KEYS && effective &&
        !memcmp(offline->config, effective->digest, 32) &&
        metadata_equal(&before, &offline->source_identity) &&
        tbset_fd >= 0 && !fstat(tbset_fd, &raw) &&
        metadata_equal(&raw, &offline->raw_identity) &&
        g_strcmp0(getenv("LATCD_OFFLINE_SOURCE_REUSE"), "0")) {
        path = pin_source_snapshot(offline->snapshot, temporary_dir);
        if (path) {
            memcpy(digest, offline->source, 32);
            offline_reused = true;
        }
    }
    GHashTable *tables[] = {service->active, service->deferred};
    for (size_t table_index = 0;
         !path && table_index < G_N_ELEMENTS(tables); table_index++) {
        if (!tables[table_index]) continue;
        GHashTableIter iterator;
        gpointer value;
        g_hash_table_iter_init(&iterator, tables[table_index]);
        while (g_hash_table_iter_next(&iterator, NULL, &value)) {
            LatcdJob *job = value;
            if ((!pe32 && job->pe32) ||
                !metadata_equal(&before, &job->source_identity)) continue;
            path = pin_source_snapshot(job->snapshot, temporary_dir);
            if (path) {
                memcpy(digest, job->digest, 32);
                snapshot_pe32 = job->pe32;
            }
            break;
        }
    }
    pthread_mutex_unlock(&service->lock);
    if (!path) return NULL;

    /* The private link pins the snapshot while the worker finishes its job. */
    int snapshot = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    bool equal = snapshot >= 0 && !fstat(snapshot, &snapshot_before) &&
        S_ISREG(snapshot_before.st_mode) &&
        snapshot_before.st_size == before.st_size;
    unsigned char source_bytes[128 * 1024], snapshot_bytes[128 * 1024];
    for (off_t offset = 0; equal && offset < before.st_size;) {
        size_t size = MIN(sizeof(source_bytes), (uint64_t)(before.st_size - offset));
        ssize_t a, b;
        do {
            a = pread(source_fd, source_bytes, size, offset);
        } while (a < 0 && errno == EINTR);
        do {
            b = pread(snapshot, snapshot_bytes, size, offset);
        } while (b < 0 && errno == EINTR);
        equal = a == (ssize_t)size && b == a &&
                !memcmp(source_bytes, snapshot_bytes, size);
        offset += size;
    }
    equal = equal && !fstat(source_fd, &after) &&
        metadata_equal(&before, &after) &&
        !fstat(snapshot, &snapshot_after) &&
        metadata_equal(&snapshot_before, &snapshot_after);
    if (snapshot >= 0) close(snapshot);
    if (!equal) {
        unlink(path);
        g_free(path);
        return NULL;
    }
    *identity = before;
    if (pe32) *pe32 = snapshot_pe32;
    if (offline_reused && compile_timing_enabled()) {
        char source[65];
        digest_hex(digest, source);
        fprintf(stderr, "latcd: timing offline source snapshot reused source=%s wall_ms=%" PRIi64 "\n",
                source, elapsed_ms(started));
    }
    return path;
}

static void service_defer_request_locked(
    LatcdService *service, uint64_t session_id, const char key[130],
    const char source_key[65], const struct stat *identity, char *snapshot,
    char *tbset, bool tbset_canonical, bool pe32,
    uint64_t source_size, uint64_t accepted_sequence,
    int64_t request_arrived_at_us, bool tbset_changed,
    const LatcdRequestV2 *request, const LatcdEffectiveConfig *effective,
    bool wait_for_flush, LatcdResponseV2 *response)
{
    LatcdSourceState *source_state = source_state_locked(service, source_key);
    source_state->runtime_accepted_sequence = accepted_sequence;

    bool ready = !wait_for_flush;
    if (session_id) {
        LatcdSession *session = session_lookup_locked(service, session_id);
        if (session && !session->closed) {
            session_note_source_locked(session, source_key);
            ready = false;
        }
    }

    LatcdJob *deferred = g_hash_table_lookup(service->deferred, key);
    if (deferred) {
        uint64_t previous_size = deferred->source_size;
        deferred->accepted_sequence = MAX(deferred->accepted_sequence,
                                           accepted_sequence);
        deferred->source_size = MAX(deferred->source_size, source_size);
        if (deferred->source_size > previous_size) {
            service->deferred_bytes += deferred->source_size - previous_size;
        }
        deferred->priority = MAX(deferred->priority, request->priority);
        deferred->batch = true;
        deferred->ready_at_us = ready ? 0 : INT64_MAX;
        deferred->eligible_at_us = ready ? g_get_monotonic_time() : INT64_MAX;
        if (tbset_changed) deferred->dirty_merges++;
        service->deduplicated++;
        unlink(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(snapshot);
        g_free(tbset);
    } else {
        deferred = g_new0(LatcdJob, 1);
        deferred->snapshot = snapshot;
        deferred->source_identity = *identity;
        deferred->tbset = tbset;
        deferred->tbset_canonical = tbset_canonical;
        deferred->pe32 = pe32;
        deferred->source_only = request->operation == LATCD_OP_REGISTER_SINGLE_SESSION_SOURCE ||
                                request->operation == LATCD_OP_MARK_SINGLE_SESSION_PATHS;
        deferred->single_static_requests = deferred->source_only;
        if (effective) {
            deferred->effective = *effective;
            g_bytes_ref(deferred->effective.bytes);
        }
        g_strlcpy(deferred->key, key, sizeof(deferred->key));
        g_strlcpy(deferred->source_key, source_key,
                  sizeof(deferred->source_key));
        memcpy(deferred->digest, response->source_sha256,
               sizeof(deferred->digest));
        deferred->priority = request->priority;
        deferred->batch = true;
        deferred->sequence = accepted_sequence;
        deferred->accepted_sequence = accepted_sequence;
        deferred->source_size = source_size;
        deferred->batch_started_at_us = g_get_monotonic_time();
        deferred->ready_at_us = ready ? 0 : INT64_MAX;
        deferred->request_arrived_at_us = request_arrived_at_us;
        deferred->eligible_at_us = ready ? deferred->batch_started_at_us :
                                          INT64_MAX;
        g_hash_table_insert(service->deferred, g_strdup(key), deferred);
        service->deferred_bytes += source_size;
    }
    response->status = LATCD_STATUS_OK;
    response->published_sequence = source_state->published_sequence;
    snprintf(response->message, sizeof(response->message),
             "deferred: %s%s", key, ready ? " ready" : "");
    write_stats_locked(service);
}

static int service_queue_request_configured(LatcdService *service, int source_fd,
                                 int tbset_fd, const char *journal_config_path,
                                 const LatcdRequestV2 *request,
                                 const LatcdEffectiveConfig *effective,
                                 const uint8_t *journal_source,
                                 LatcdResponseV2 *response)
{
    response_init(response, request->request_id);
    bool resolved_path = request->operation == LATCD_OP_MARK_SINGLE_SESSION_PATHS;
    bool source_only = resolved_path || request->operation == LATCD_OP_REGISTER_SINGLE_SESSION_SOURCE;
    if (service->single_generation && !effective) {
        response->status = LATCD_STATUS_INVALID_MODULE;
        g_strlcpy(response->message, "single-generation cache requires effective configuration",
                  sizeof(response->message));
        return -1;
    }
    int64_t request_arrived_at_us = g_get_monotonic_time();
    char error[sizeof(response->message)] = {0};
    char *temporary_dir = g_build_filename(service->config->cache_dir,
                                            ".tmp", NULL);
    char *snapshot = NULL;
    char *tbset = NULL;
    struct stat identity;
    bool pe32 = false;
    bool *pe32_mode = effective && (source_only || (tbset_fd >= 0 &&
        (journal_source || request->operation == LATCD_OP_SUBMIT_SINGLE_KEYS ||
         request->operation == LATCD_OP_SUBMIT_SINGLE_SESSION_KEYS))) ? &pe32 : NULL;
    snapshot = reuse_known_source(service, source_fd, tbset_fd, effective, request, temporary_dir,
                                  response->source_sha256, &identity, pe32_mode);
    bool source_reused = snapshot != NULL;
    if (!snapshot && snapshot_source(source_fd, temporary_dir,
                        service->config->max_input, &snapshot,
                        response->source_sha256, &identity, pe32_mode,
                        error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_SOURCE;
        g_strlcpy(response->message, error, sizeof(response->message));
        g_free(temporary_dir);
        return -1;
    }
    if (journal_source && memcmp(response->source_sha256, journal_source, 32)) {
        response->status = LATCD_STATUS_BAD_SOURCE;
        g_strlcpy(response->message, "journal source identity mismatch",
                  sizeof(response->message));
        unlink(snapshot);
        g_free(snapshot);
        g_free(temporary_dir);
        return -1;
    }
    char source_key[65];
    digest_hex(response->source_sha256, source_key);
    if (effective && configured_current_reply(service, tbset_fd, pe32, effective, response)) {
        unlink(snapshot);
        g_free(snapshot);
        g_free(temporary_dir);
        return response->status == LATCD_STATUS_OK ? 0 : -1;
    }
    /* Reuse the verified snapshot digest after cold-path resolution. */
    bool cold_pe = resolved_path && trusted_identities_enabled() &&
        identity.st_uid == geteuid() &&
        (trusted_pe_source_stat(&identity) ||
         identity.st_size >= LAT_PE_PREPARATION_MIN_SIZE) &&
        lat_pe_image_has_magic_fd_v2(source_fd);
    bool cold_pe_identity = cold_pe && trusted_pe_source_stat(&identity);
    if (!source_reused && (!effective || cold_pe_identity)) {
        publish_file_identity(service->config, false, &identity,
                              response->source_sha256);
    }
    if (cold_pe && !cold_pe_identity && identity.st_size >= LAT_PE_PREPARATION_MIN_SIZE) {
        publish_file_digest_record(service->config, false,
                                   LAT_PE_PREPARATION_HINT_PREFIX,
                                   &identity, response->source_sha256);
    }
    if (tbset_fd >= 0 && snapshot_tbset(
            tbset_fd, snapshot, temporary_dir, response->source_sha256, pe32,
            effective || request->operation == LATCD_OP_SUBMIT_STATIC_KEYS ? NULL :
                service->config,
            journal_config_path, &tbset, error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, error, sizeof(response->message));
        unlink(snapshot);
        g_free(snapshot);
        g_free(temporary_dir);
        return -1;
    }
    bool request_counted = false;
    if (service->single_generation && !effective) {
        pthread_mutex_lock(&service->lock);
        service->requests++;
        if (source_reused) service->source_reuses++;
        else service->source_snapshots++;
        request_counted = true;
        LatcdSourceState *single_state = source_state_locked(
            service, source_key);
        if (single_state->single_generation_frozen ||
            single_state->single_generation_complete) {
            bool covered = single_state->single_generation_complete &&
                ((!tbset && cache_contains(service->config,
                                          response->source_sha256)) ||
                 (tbset && cache_contains_tbset(
                     service->config, response->source_sha256, tbset)));
            uint64_t terminal_sequence =
                single_state->single_generation_sequence ?
                single_state->single_generation_sequence :
                single_state->published_sequence;
            response->status = LATCD_STATUS_OK;
            response->accepted_sequence = terminal_sequence;
            response->published_sequence = terminal_sequence;
            if (covered) {
                service->cache_hits++;
                g_strlcpy(response->message, "single-generation cache hit",
                          sizeof(response->message));
            } else {
                uint64_t ignored_keys = tbset ?
                    tbset_record_count(tbset, response->source_sha256) : 0;
                if (ignored_keys == UINT64_MAX) ignored_keys = 0;
                service->single_generation_ignored_requests++;
                service->single_generation_ignored_keys += ignored_keys;
                snprintf(response->message, sizeof(response->message),
                         "single generation %s: late keys left to JIT",
                         single_state->single_generation_complete ?
                         "complete" : "frozen");
                if (compile_timing_enabled()) {
                    fprintf(stderr,
                            "latcd: timing single_generation event=ignore"
                            " source=%s request=%" PRIu64
                            " sequence=%" PRIu64 " keys=%" PRIu64 "\n",
                            source_key, request->request_id, terminal_sequence,
                            ignored_keys);
                }
            }
            write_stats_locked(service);
            pthread_mutex_unlock(&service->lock);
            unlink(snapshot);
            if (tbset) unlink(tbset);
            g_free(snapshot);
            g_free(tbset);
            g_free(temporary_dir);
            return 0;
        }
        pthread_mutex_unlock(&service->lock);
    }
    bool single_static_requests = request->operation == LATCD_OP_SUBMIT_SINGLE_STATIC_KEYS;
    LatcdSourceState *bound = NULL;
    if (effective) {
        pthread_mutex_lock(&service->lock);
        char pending_key[130];
        snprintf(pending_key, sizeof(pending_key), "%s-tbset", source_key);
        LatcdJob *active = g_hash_table_lookup(service->active, pending_key);
        LatcdJob *deferred = g_hash_table_lookup(service->deferred, pending_key);
        if (source_only) {
            LatcdSession *session = session_lookup_locked(service, request->request_id);
            if (!resolved_path && (!session || session->closed ||
                !session_participant_lookup_locked(session, request->sequence))) {
                response->status = LATCD_STATUS_BAD_REQUEST;
                g_strlcpy(response->message, "source registration requires a live participant",
                          sizeof(response->message));
                goto reject_configured;
            }
            uint64_t bytes = service->deferred_bytes;
            uint64_t limit = service->config->max_queue_bytes;
            if (!deferred && !active &&
                (g_hash_table_size(service->deferred) >= LATCD_MAX_DEFERRED_SOURCES ||
                 bytes > limit || (uint64_t)identity.st_size > limit - bytes)) {
                service->queue_full++;
                response->status = LATCD_STATUS_QUEUE_FULL;
                g_strlcpy(response->message, "deferred source capacity exhausted",
                          sizeof(response->message));
                goto reject_configured;
            }
        }
        if ((active && active->source_only != source_only) ||
            (deferred && deferred->source_only != source_only)) {
            response->status = LATCD_STATUS_INVALID_MODULE;
            g_strlcpy(response->message, "different request origin for pending single generation",
                      sizeof(response->message));
            goto reject_configured;
        }
        bound = source_state_locked(service, source_key);
        if (!bound->single_generation_evicted && (bound->single_generation_config_bound ?
            memcmp(bound->single_generation_config, effective->digest, 32) != 0 :
            bound->accepted_sequence || bound->single_generation_needs_configured_request)) {
            response->status = LATCD_STATUS_INVALID_MODULE;
            g_strlcpy(response->message, "incompatible pending single-generation configuration",
                      sizeof(response->message));
            goto reject_configured;
        }
        if (bound->single_generation_complete) {
            /* A configured disk lookup missed. Do not substitute the old
             * terminal state during the eviction worker's handoff. */
            response->status = LATCD_STATUS_INVALID_MODULE;
            g_strlcpy(response->message, "single-generation current changed; retry cold request",
                      sizeof(response->message));
            goto reject_configured;
        }
        if (bound->single_generation_frozen) {
            response->status = LATCD_STATUS_OK;
            if (source_only) response->accepted_sequence = bound->single_generation_sequence;
            g_strlcpy(response->message, source_only ? "source already admitted" :
                      "single-generation closed: late keys left to JIT",
                      sizeof(response->message));
            goto reject_configured;
        }
        g_autofree char *legacy_name = g_strdup_printf("%s.tbset", source_key);
        g_autofree char *legacy_path = g_build_filename(service->config->cache_dir,
                                                        ".tbsets", legacy_name, NULL);
        struct stat legacy;
        if (!lstat(legacy_path, &legacy) || errno != ENOENT) {
            response->status = LATCD_STATUS_INVALID_MODULE;
            g_strlcpy(response->message, "legacy pending TBSET cannot seed configured generation",
                      sizeof(response->message));
            goto reject_configured;
        }
        g_autofree char *other_name = configured_tbset_name(source_key,
            effective->digest, !single_static_requests);
        g_autofree char *other = g_build_filename(service->config->cache_dir,
                                                    ".tbsets", other_name, NULL);
        /* A cold offline generation must not inherit runtime keys, including
         * pending keys from before a daemon restart. */
        g_autofree char *static_name = source_only ?
            configured_tbset_name(source_key, effective->digest, true) : NULL;
        g_autofree char *static_pending = static_name ?
            g_build_filename(service->config->cache_dir, ".tbsets", static_name, NULL) : NULL;
        if (!lstat(other, &legacy) || errno != ENOENT ||
            (static_pending && (!lstat(static_pending, &legacy) || errno != ENOENT))) {
            response->status = LATCD_STATUS_INVALID_MODULE;
            g_strlcpy(response->message, "different request origin for pending single generation",
                      sizeof(response->message));
            goto reject_configured;
        }
    }
    bool tbset_canonical = false;
    bool tbset_changed = false;
    bool static_tbset = request->operation == LATCD_OP_SUBMIT_STATIC_KEYS;
    if (tbset && !static_tbset) {
        char *canonical = NULL;
        if (merge_tbset_configured(service->config, response->source_sha256,
                        effective, single_static_requests, pe32, tbset,
                        &canonical, &tbset_changed,
                        error, sizeof(error))) {
            response->status = LATCD_STATUS_BAD_REQUEST;
            g_strlcpy(response->message, error, sizeof(response->message));
            if (effective) goto reject_configured;
            unlink(snapshot);
            unlink(tbset);
            g_free(snapshot);
            g_free(tbset);
            g_free(temporary_dir);
            return -1;
        }
        unlink(tbset);
        g_free(tbset);
        tbset = canonical;
        tbset_canonical = true;
    }
    if (bound) {
        bound->single_generation_evicted = false;
        bound->single_generation_needs_configured_request = true;
        bound->single_generation_config_bound = true;
        memcpy(bound->single_generation_config, effective->digest, 32);
    }
    g_clear_pointer(&temporary_dir, g_free);
    char key[130];
    digest_hex(response->source_sha256, key);
    if (static_tbset) {
        gchar *contents = NULL;
        gsize size = 0;
        if (!g_file_get_contents(tbset, &contents, &size, NULL)) {
            response->status = LATCD_STATUS_IO_ERROR;
            g_strlcpy(response->message, "cannot hash static TB set",
                      sizeof(response->message));
            unlink(snapshot);
            unlink(tbset);
            g_free(snapshot);
            g_free(tbset);
            return -1;
        }
        gchar *hash = lat_file_digest_hex((guchar *)contents, size);
        snprintf(key + 64, sizeof(key) - 64, "-%s", hash);
        g_free(hash);
        g_free(contents);
    } else if (tbset || source_only) {
        snprintf(key + 64, sizeof(key) - 64, "-tbset");
    }
    struct stat snapshot_status;
    if (stat(snapshot, &snapshot_status) || snapshot_status.st_size < 0) {
        response->status = LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message, "cannot inspect source snapshot",
                  sizeof(response->message));
        unlink(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(snapshot);
        g_free(tbset);
        if (effective) pthread_mutex_unlock(&service->lock);
        return -1;
    }
    uint64_t source_size = snapshot_status.st_size;

    if (!effective) pthread_mutex_lock(&service->lock);
    if (!request_counted) {
        service->requests++;
        if (source_reused) service->source_reuses++;
        else service->source_snapshots++;
    }
    LatcdSourceState *source_state = source_state_locked(service, source_key);
    LatcdJob *source_active = source_only ? g_hash_table_lookup(service->active, key) : NULL;
    if (source_active) {
        service->deduplicated++;
        response->status = LATCD_STATUS_OK;
        response->accepted_sequence = source_active->accepted_sequence;
        g_strlcpy(response->message, "source already admitted", sizeof(response->message));
        write_stats_locked(service);
        goto reject_configured;
    }
    uint64_t accepted_sequence = ++service->next_sequence;
    uint64_t previous_accepted = source_state->accepted_sequence;
    source_state->accepted_sequence = accepted_sequence;
    response->accepted_sequence = accepted_sequence;
    response->published_sequence = source_state->published_sequence;
    if (!effective && !tbset && cache_contains(service->config,
                                   response->source_sha256)) {
        service->cache_hits++;
        source_state->published_sequence = accepted_sequence;
        source_state->runtime_accepted_sequence = accepted_sequence;
        response->published_sequence = accepted_sequence;
        response->status = LATCD_STATUS_OK;
        snprintf(response->message, sizeof(response->message),
                 "cache hit: %s", key);
        write_stats_locked(service);
        pthread_mutex_unlock(&service->lock);
        unlink(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(snapshot);
        g_free(tbset);
        return 0;
    }
    if (!effective && tbset_canonical &&
        cache_contains_tbset(service->config, response->source_sha256,
                             tbset)) {
        service->cache_hits++;
        source_state->published_sequence = accepted_sequence;
        source_state->runtime_accepted_sequence = accepted_sequence;
        response->published_sequence = accepted_sequence;
        response->status = LATCD_STATUS_OK;
        snprintf(response->message, sizeof(response->message),
                 "cache hit: %s", key);
        write_stats_locked(service);
        pthread_mutex_unlock(&service->lock);
        unlink(snapshot);
        g_free(snapshot);
        g_free(tbset);
        return 0;
    }
    bool session_request = source_only || request->operation == LATCD_OP_SUBMIT_SESSION_KEYS ||
                           request->operation == LATCD_OP_SUBMIT_SINGLE_SESSION_KEYS;
    bool journal_request = journal_source != NULL;
    if (((session_request || journal_request) &&
         (!effective || !g_hash_table_contains(service->active, key))) ||
        (effective && g_hash_table_contains(service->deferred, key))) {
        service_defer_request_locked(
            service, session_request && !resolved_path ? request->request_id : 0,
            key, source_key, &identity,
            snapshot, tbset, tbset_canonical, pe32, source_size, accepted_sequence,
            request_arrived_at_us, tbset_changed, request, effective,
            journal_request && !service->config->deferred_auto, response);
        pthread_mutex_unlock(&service->lock);
        return 0;
    }
    if (g_hash_table_contains(service->active, key)) {
        LatcdJob *active = g_hash_table_lookup(service->active, key);
        if (tbset_canonical && tbset_changed && active) {
            int64_t now = g_get_monotonic_time();
            active->dirty_merges++;
            if (active->running) {
                if (!active->dirty) active->batch_started_at_us = now;
                active->dirty = true;
            }
            if (active->flush_sequence > (active->running ?
                                          active->compile_sequence : 0)) {
                active->ready_at_us = 0;
                active->eligible_at_us = now;
            } else if (service->config->flush_only) {
                active->ready_at_us = INT64_MAX;
                active->eligible_at_us = INT64_MAX;
            } else if (!active->running) {
                int64_t quiet_ready = now + LATCD_BATCH_QUIET_US;
                int64_t maximum_ready = active->batch_started_at_us +
                                        LATCD_BATCH_MAX_US;
                active->ready_at_us = quiet_ready < maximum_ready ?
                                      quiet_ready : maximum_ready;
                active->eligible_at_us = active->ready_at_us;
            } else {
                int64_t quiet_ready = now + LATCD_BATCH_QUIET_US;
                int64_t maximum_ready = active->batch_started_at_us +
                                        LATCD_BATCH_MAX_US;
                active->ready_at_us = quiet_ready < maximum_ready ?
                                      quiet_ready : maximum_ready;
                active->eligible_at_us = active->ready_at_us;
            }
        }
        if (active && accepted_sequence > active->accepted_sequence) {
            active->accepted_sequence = accepted_sequence;
        }
        if (static_tbset) {
            LatcdStaticBarrier *barrier = g_hash_table_lookup(
                service->static_barriers, key);
            if (barrier) barrier->last_sequence = accepted_sequence;
        }
        service->deduplicated++;
        if (!static_tbset) {
            source_state->runtime_accepted_sequence = accepted_sequence;
        }
        response->status = LATCD_STATUS_OK;
        snprintf(response->message, sizeof(response->message),
                 "deduplicated: %s", key);
        write_stats_locked(service);
        pthread_mutex_unlock(&service->lock);
        unlink(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(snapshot);
        g_free(tbset);
        return 0;
    }
    LatcdNegativeEntry *negative = g_hash_table_lookup(service->negative, key);
    if (negative && negative->retry_at_us > g_get_monotonic_time()) {
        source_state->accepted_sequence = previous_accepted;
        response->accepted_sequence = previous_accepted;
        service->negative_hits++;
        response->status = LATCD_STATUS_NEGATIVE_CACHE;
        snprintf(response->message, sizeof(response->message),
                 "negative cache: retry in %" PRId64 " ms",
                 (negative->retry_at_us - g_get_monotonic_time()) / 1000);
        write_stats_locked(service);
        pthread_mutex_unlock(&service->lock);
        unlink(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(snapshot);
        g_free(tbset);
        return -1;
    }
    unsigned queue_limit = service->config->max_jobs;
    if (single_static_requests && !service->config->max_jobs_explicit) {
        queue_limit = MAX(queue_limit, service->config->offline_lookahead);
    }
    if (service->queue->len >= queue_limit ||
        source_size > service->config->max_queue_bytes -
                      service->queued_bytes) {
        source_state->accepted_sequence = previous_accepted;
        response->accepted_sequence = previous_accepted;
        service->queue_full++;
        response->status = LATCD_STATUS_QUEUE_FULL;
        g_strlcpy(response->message, "compiler queue is full",
                  sizeof(response->message));
        write_stats_locked(service);
        pthread_mutex_unlock(&service->lock);
        unlink(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(snapshot);
        g_free(tbset);
        return -1;
    }
    LatcdJob *job = g_new0(LatcdJob, 1);
    job->snapshot = snapshot;
    job->source_identity = identity;
    job->tbset = tbset;
    job->tbset_canonical = tbset_canonical;
    job->static_tbset = static_tbset;
    job->single_static_requests = single_static_requests;
    job->pe32 = pe32;
    if (effective) {
        job->effective = *effective;
        g_bytes_ref(job->effective.bytes);
    }
    g_strlcpy(job->key, key, sizeof(job->key));
    memcpy(job->source_key, key, 64);
    job->source_key[64] = '\0';
    memcpy(job->digest, response->source_sha256, sizeof(job->digest));
    job->priority = request->priority;
    job->sequence = accepted_sequence;
    job->accepted_sequence = accepted_sequence;
    LatcdOfflinePlan *offline = service->offline_plan;
    struct stat submitted;
    if (offline && single_static_requests && !offline->sequence && tbset_changed &&
        !memcmp(offline->source, response->source_sha256, 32) &&
        !memcmp(offline->config, effective->digest, 32) &&
        !fstat(tbset_fd, &submitted) && metadata_equal(&offline->raw_identity, &submitted)) {
        offline->sequence = accepted_sequence;
    }
    job->source_size = source_size;
    job->batch_started_at_us = g_get_monotonic_time();
    job->request_arrived_at_us = request_arrived_at_us;
    job->ready_at_us = service->config->flush_only ? INT64_MAX :
                       job->batch_started_at_us + LATCD_BATCH_QUIET_US;
    job->eligible_at_us = job->ready_at_us;
    if (static_tbset) {
        LatcdStaticBarrier *barrier = g_hash_table_lookup(
            service->static_barriers, key);
        if (!barrier) {
            barrier = g_new0(LatcdStaticBarrier, 1);
            g_strlcpy(barrier->source_key, source_key,
                      sizeof(barrier->source_key));
            barrier->first_sequence = accepted_sequence;
            g_hash_table_insert(service->static_barriers, g_strdup(key),
                                barrier);
        }
        barrier->last_sequence = accepted_sequence;
        barrier->failed = false;
    }
    g_ptr_array_add(service->queue, job);
    service->queued_bytes += source_size;
    g_hash_table_insert(service->active, g_strdup(key), job);
    service->queued++;
    if (!static_tbset) {
        source_state->runtime_accepted_sequence = accepted_sequence;
    }
    response->status = LATCD_STATUS_OK;
    snprintf(response->message, sizeof(response->message), "queued: %s", key);
    write_stats_locked(service);
    pthread_cond_signal(&service->ready);
    pthread_mutex_unlock(&service->lock);
    return 0;

reject_configured:
    pthread_mutex_unlock(&service->lock);
    unlink(snapshot);
    if (tbset) unlink(tbset);
    g_free(snapshot);
    g_free(tbset);
    g_free(temporary_dir);
    return response->status == LATCD_STATUS_OK ? 0 : -1;
}

static int service_queue_request(LatcdService *service, int source_fd, int tbset_fd,
                                 const char *journal_config_path,
                                 const LatcdRequestV2 *request,
                                 LatcdResponseV2 *response)
{
    return service_queue_request_configured(service, source_fd, tbset_fd,
                                            journal_config_path,
                                            request, NULL, NULL, response);
}

static void cold_path_free(gpointer opaque)
{
    LatcdColdPath *mark = opaque;
    g_bytes_unref(mark->effective.bytes);
    g_free(mark->path);
    g_free(mark);
}

static void mark_cold_paths(LatcdService *service, int paths_fd, int config_fd,
                            const LatcdRequestV2 *request, LatcdResponseV2 *response)
{
    response_init(response, request->request_id);
    LatcdEffectiveConfig effective = {0};
    if (configured_request_identity(service, config_fd, &effective, response)) return;
    g_autoptr(GBytes) config = effective.bytes;
    const int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
    int seals = fcntl(paths_fd, F_GET_SEALS);
    struct stat st;
    response->status = LATCD_STATUS_BAD_REQUEST;
    g_strlcpy(response->message, "invalid sealed cold path list", sizeof(response->message));
    if (seals < 0 || (seals & required) != required || fstat(paths_fd, &st) ||
        st.st_size <= 0 || st.st_size > LATCD_COLD_PATH_BYTES) return;
    size_t size = st.st_size;
    g_autofree char *bytes = g_malloc(size);
    if (pread(paths_fd, bytes, size, 0) != (ssize_t)size) return;
    g_autoptr(GHashTable) paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    char digest[65];
    digest_hex(effective.digest, digest);
    for (size_t pos = 0; pos < size;) {
        const char *path = bytes + pos;
        const char *end = memchr(path, 0, size - pos);
        if (!end || path[0] != '/' || end - path < 2 || end - path >= PATH_MAX) return;
        g_hash_table_insert(paths, g_strdup_printf("%s:%s", digest, path), (gpointer)path);
        pos += end - path + 1;
    }

    pthread_mutex_lock(&service->lock);
    LatcdSession *session = session_lookup_locked(service, request->request_id);
    if (!session || session->closed ||
        !session_participant_lookup_locked(session, request->sequence)) {
        g_strlcpy(response->message, "path registration requires a live participant",
                  sizeof(response->message));
        goto out;
    }
    GHashTableIter iterator;
    gpointer key, path;
    unsigned count = g_hash_table_size(service->cold_paths);
    g_hash_table_iter_init(&iterator, paths);
    while (g_hash_table_iter_next(&iterator, &key, NULL)) {
        count += !g_hash_table_contains(service->cold_paths, key);
    }
    if (count > LATCD_MAX_DEFERRED_SOURCES) {
        service->queue_full++;
        response->status = LATCD_STATUS_QUEUE_FULL;
        g_strlcpy(response->message, "cold path capacity exhausted", sizeof(response->message));
        goto out;
    }
    g_hash_table_iter_init(&iterator, paths);
    while (g_hash_table_iter_next(&iterator, &key, &path)) {
        if (!g_hash_table_contains(service->cold_paths, key)) {
            LatcdColdPath *mark = g_new0(LatcdColdPath, 1);
            mark->path = g_strdup(path);
            mark->effective = effective;
            g_bytes_ref(config);
            g_hash_table_insert(service->cold_paths, g_strdup(key), mark);
            service->cold_path_marks++;
        }
        if (!g_hash_table_contains(session->cold_paths, key)) {
            g_hash_table_add(session->cold_paths, g_strdup(key));
        }
    }
    response->status = LATCD_STATUS_OK;
    g_strlcpy(response->message, "cold paths marked", sizeof(response->message));
    write_stats_locked(service);
out:
    pthread_mutex_unlock(&service->lock);
}

static bool cold_path_held_locked(LatcdService *service, const char *key)
{
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->sessions);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdSession *session = value;
        if (!session->closed && g_hash_table_contains(session->cold_paths, key)) return true;
    }
    return false;
}

static unsigned release_cold_paths(LatcdService *service, bool flush, const char *only_path)
{
    g_autoptr(GPtrArray) ready = g_ptr_array_new_with_free_func(cold_path_free);
    GHashTableIter iterator;
    gpointer key, value;
    pthread_mutex_lock(&service->lock);
    g_hash_table_iter_init(&iterator, service->cold_paths);
    while (g_hash_table_iter_next(&iterator, &key, &value)) {
        LatcdColdPath *mark = value;
        if ((!flush && cold_path_held_locked(service, key)) ||
            (only_path && strcmp(only_path, mark->path))) continue;
        g_hash_table_iter_steal(&iterator);
        g_free(key);
        g_ptr_array_add(ready, mark);
    }
    pthread_mutex_unlock(&service->lock);

    unsigned failures = 0;
    const LatcdRequestV2 request = {
        .operation = LATCD_OP_MARK_SINGLE_SESSION_PATHS,
        .priority = LATCD_PRIORITY_LIBRARY,
    };
    for (guint i = 0; i < ready->len; i++) {
        const LatcdColdPath *mark = g_ptr_array_index(ready, i);
        LatcdResponseV2 response;
        int fd = open(mark->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            fprintf(stderr, "latcd: cannot open marked cold source %s: %s\n",
                    mark->path, strerror(errno));
            failures++;
            continue;
        }
        /* Use the existing fd-based admission and publication checks. */
        service_queue_request_configured(service, fd, -1, NULL, &request,
                                         &mark->effective, NULL, &response);
        close(fd);
        if (response.status != LATCD_STATUS_OK) {
            fprintf(stderr, "latcd: cannot admit marked cold source %s: %s\n",
                    mark->path, response.message);
            failures++;
        }
    }
    if (failures) {
        pthread_mutex_lock(&service->lock);
        service->cold_path_failures += failures;
        write_stats_locked(service);
        pthread_mutex_unlock(&service->lock);
    }
    return failures;
}

static bool flush_cold_paths(LatcdService *service, int source_fd,
                             const LatcdRequestV2 *request, LatcdResponseV2 *response)
{
    char path[PATH_MAX];
    const char *only_path = NULL;
    if (request->operation == LATCD_OP_FLUSH_SOURCE) {
        char link[32];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", source_fd);
        ssize_t n = readlink(link, path, sizeof(path));
        if (n <= 0 || n >= (ssize_t)sizeof(path)) return false;
        path[n] = '\0';
        only_path = path;
    }
    unsigned failed = release_cold_paths(service, true, only_path);
    if (failed || (!only_path && service->cold_path_failures)) {
        response->status = LATCD_STATUS_COMPILE_FAILED;
        g_strlcpy(response->message, "marked cold source admission failed",
                  sizeof(response->message));
        return true;
    }
    return false;
}

static void configured_submit_request(LatcdService *service, int source_fd,
                                     int tbset_fd, int config_fd,
                                     const LatcdRequestV2 *request,
                                     LatcdResponseV2 *response)
{
    LatcdEffectiveConfig effective = {0};
    response_init(response, request->request_id);
    if (configured_request_identity(service, config_fd, &effective, response)) return;
    service_queue_request_configured(service, source_fd, tbset_fd, NULL, request,
                                     &effective, NULL, response);
    g_bytes_unref(effective.bytes);
}

static bool deferred_remove_locked(LatcdService *service, const char *key,
                                   LatcdJob **job)
{
    gpointer stored_key = NULL;
    gpointer stored_job = NULL;
    if (!g_hash_table_lookup_extended(service->deferred, key, &stored_key,
                                      &stored_job)) {
        return false;
    }
    g_hash_table_steal(service->deferred, key);
    g_free(stored_key);
    *job = stored_job;
    return true;
}

static bool schedule_one_deferred_locked(LatcdService *service,
                                         LatcdJob *deferred)
{
    if (deferred->ready_at_us != 0) return false;
    LatcdNegativeEntry *negative = g_hash_table_lookup(service->negative,
                                                       deferred->key);
    if (negative && negative->retry_at_us > g_get_monotonic_time()) {
        return false;
    }

    LatcdSourceState *state = source_state_locked(service,
                                                   deferred->source_key);
    LatcdJob *active = g_hash_table_lookup(service->active, deferred->key);
    if (active) {
        if (deferred->accepted_sequence > active->accepted_sequence) {
            active->accepted_sequence = deferred->accepted_sequence;
            active->dirty = true;
            active->dirty_merges++;
        }
        active->source_size = MAX(active->source_size, deferred->source_size);
        active->priority = MAX(active->priority, deferred->priority);
        active->batch = active->batch || deferred->batch;
        if (!active->running) {
            active->ready_at_us = 0;
            active->eligible_at_us = g_get_monotonic_time();
        }
        state->runtime_accepted_sequence = MAX(
            state->runtime_accepted_sequence, deferred->accepted_sequence);
        if (deferred_remove_locked(service, deferred->key, &deferred)) {
            service->deferred_bytes -= deferred->source_size;
            job_free(deferred);
        }
        return true;
    }

    if (service->queue->len >= service->config->max_jobs ||
        service->queued_bytes > service->config->max_queue_bytes ||
        deferred->source_size > service->config->max_queue_bytes -
                               service->queued_bytes) {
        return false;
    }
    if (!deferred_remove_locked(service, deferred->key, &deferred)) {
        return false;
    }
    service->deferred_bytes -= deferred->source_size;
    int64_t now = g_get_monotonic_time();
    deferred->ready_at_us = 0;
    deferred->eligible_at_us = now;
    deferred->batch_started_at_us = now;
    if (!deferred->request_arrived_at_us) {
        deferred->request_arrived_at_us = now;
    }
    state->runtime_accepted_sequence = MAX(
        state->runtime_accepted_sequence, deferred->accepted_sequence);
    g_ptr_array_add(service->queue, deferred);
    service->queued_bytes += deferred->source_size;
    g_hash_table_insert(service->active, g_strdup(deferred->key), deferred);
    service->queued++;
    pthread_cond_broadcast(&service->ready);
    return true;
}

static unsigned schedule_ready_deferred_locked(LatcdService *service)
{
    unsigned scheduled = 0;
    if (!service->deferred) return 0;
    for (;;) {
        bool progress = false;
        GPtrArray *ready = g_ptr_array_new();
        GHashTableIter iterator;
        gpointer value;
        g_hash_table_iter_init(&iterator, service->deferred);
        while (g_hash_table_iter_next(&iterator, NULL, &value)) {
            LatcdJob *job = value;
            if (!job->ready_at_us) g_ptr_array_add(ready, job);
        }
        g_ptr_array_sort(ready, (GCompareFunc)deferred_job_compare);
        for (guint i = 0; i < ready->len; i++) {
            LatcdJob *job = g_ptr_array_index(ready, i);
            if (schedule_one_deferred_locked(service, job)) {
                scheduled++;
                progress = true;
                break;
            }
        }
        g_ptr_array_free(ready, TRUE);
        if (!progress) break;
    }
    if (scheduled) write_stats_locked(service);
    return scheduled;
}

static void deferred_clear_locked(LatcdService *service)
{
    if (!service->deferred) return;
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->deferred);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        job_free(value);
        g_hash_table_iter_remove(&iterator);
    }
    service->deferred_bytes = 0;
}

static bool receipt_digest(int fd, char digest[65])
{
    LatFileDigest *checksum = lat_file_digest_new();
    struct stat st;
    uint8_t buffer[65536];
    off_t offset = 0;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode);

    while (ok && offset < st.st_size) {
        ssize_t count = pread(fd, buffer,
            MIN(sizeof(buffer), (size_t)(st.st_size - offset)), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ok = false;
            break;
        }
        lat_file_digest_update(checksum, buffer, count);
        offset += count;
    }
    if (ok) {
        gsize size = 32;
        uint8_t raw[32];
        lat_file_digest_get(checksum, raw, &size);
        digest_hex(raw, digest);
    }
    lat_file_digest_free(checksum);
    return ok;
}

static int journal_queue_receipts(const LatcdConfig *config,
                                  LatcdService *service,
                                  const uint8_t build[32],
                                  const uint8_t codegen[32],
                                  bool skip_unchanged,
                                  LatcdResponseV2 *response)
{
    char error[sizeof(response->message)] = {0};
    unsigned count = 0;
    uint64_t received = 0;
    uint64_t accepted = 0;
    uint64_t published = 0;
    unsigned queued = 0;
    unsigned skipped = 0;
    unsigned failures = 0;
    uint64_t request_id = response->request_id;
    g_autoptr(GHashTable) unavailable = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);

    response_init(response, request_id);
    uint8_t deferred_bytes[LATCD_JOURNAL_CONFIG_LIMIT];
    ssize_t deferred_size = 0;
    bool deferred = config->deferred_auto || config->deferred_config;
    if (deferred) {
        g_autofree char *path = g_build_filename(config->cache_dir, LATCD_DEFERRED_CONFIG, NULL);
        deferred_size = read_pe_config(path, deferred_bytes, sizeof(deferred_bytes));
        if (deferred_size < 0) {
            response->status = LATCD_STATUS_IO_ERROR;
            g_strlcpy(response->message, "cannot read bound deferred configuration",
                      sizeof(response->message));
            return -1;
        }
    }
    if (latcd_journal_collect(config->cache_dir, build, codegen,
            config->max_cache_bytes, &count, &received, unavailable, error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, error, sizeof(response->message));
        return -1;
    }

    char *root_path = g_build_filename(config->cache_dir, ".journals", NULL);
    GError *scan_error = NULL;
    GDir *root_dir = g_dir_open(root_path, 0, &scan_error);
    if (!root_dir && (!scan_error || scan_error->code != G_FILE_ERROR_NOENT)) {
        response->status = LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message,
                  scan_error ? scan_error->message : "cannot open journal store",
                  sizeof(response->message));
        g_clear_error(&scan_error);
        g_free(root_path);
        return -1;
    }
    int root = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root_dir && root < 0) {
        response->status = LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message, "cannot open journal receipt root",
                  sizeof(response->message));
        g_dir_close(root_dir);
        g_free(root_path);
        return -1;
    }
    const char *name;
    while (root_dir && (name = g_dir_read_name(root_dir))) {
        if (name[0] == '.') continue;
        if (g_hash_table_contains(unavailable, name)) {
            skipped++;
            continue;
        }
        int directory = openat(root, name,
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int source = -1;
        bool path_backed = false;
        int receipt = directory >= 0 ? openat(directory, "received.tbset",
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK) : -1;
        if (receipt >= 0) {
            int opened = latcd_journal_open_receipt_source(directory, &source, &path_backed);
            if (opened > 0) {
                fprintf(stderr, "latcd: skipping journal %s: original ELF unavailable\n", name);
                skipped++;
            } else if (opened < 0) {
                snprintf(error, sizeof(error), "cannot reopen journal source %s", name);
                failures++;
            }
        }
        if (source >= 0 && receipt >= 0) {
            char digest[65] = {0};
            if (!receipt_digest(receipt, digest)) {
                failures++;
                snprintf(error, sizeof(error), "cannot hash journal receipt");
            }
            pthread_mutex_lock(&service->lock);
            const LatcdJournalReceiptState *previous = g_hash_table_lookup(
                service->journal_receipts, name);
            bool unchanged = previous &&
                !strcmp(previous->digest, digest);
            pthread_mutex_unlock(&service->lock);
            if (skip_unchanged && unchanged && !service->single_generation) {
                skipped++;
            } else if (!failures) {
            static _Atomic uint64_t request_sequence;
            LatcdRequestV2 request = {
                .magic = LATCD_REQUEST_MAGIC,
                .version = LATCD_PROTOCOL_VERSION,
                .size = sizeof(request),
                .operation = LATCD_OP_SUBMIT_KEYS,
                .priority = LATCD_PRIORITY_STARTUP,
                .request_id = atomic_fetch_add(&request_sequence, 1) + 1,
            };
            LatcdResponseV2 item;
            g_autofree char *journal_config_path = g_build_filename(
                root_path, name, "config", NULL);
            int result;
            uint8_t registered_source[32] = {0};
            if (path_backed && !deferred) {
                response_init(&item, request.request_id);
                result = fail(item.message, sizeof(item.message),
                              "original ELF journals require deferred mode");
            } else if (service->single_generation) {
                LatcdEffectiveConfig effective = {0};
                response_init(&item, request.request_id);
                uint8_t encoded[LATCD_JOURNAL_CONFIG_LIMIT];
                size_t size;
                result = latcd_journal_read_config(directory, name, build, codegen,
                    encoded, &size, registered_source, item.message, sizeof(item.message));
                if (!result) {
                    result = decode_single_config(encoded, size, &effective,
                                                   item.message, sizeof(item.message));
                }
                if (!result) {
                    result = service_queue_request_configured(service, source,
                        receipt, NULL, &request, &effective, registered_source,
                        &item);
                    g_bytes_unref(effective.bytes);
                    if (!result && !item.accepted_sequence) result = -1;
                }
            } else if (deferred) {
                uint8_t encoded[LATCD_JOURNAL_CONFIG_LIMIT];
                size_t size = 0;
                response_init(&item, request.request_id);
                result = latcd_journal_read_config(directory, name, build, codegen,
                    encoded, &size, registered_source, item.message, sizeof(item.message));
                if (!result && (size != (size_t)deferred_size ||
                    memcmp(encoded, deferred_bytes, size) ||
                    lat_pe_image_has_magic_fd_v2(source))) {
                    result = fail(item.message, sizeof(item.message),
                                  "incompatible deferred ELF journal");
                }
                if (!result) {
                    result = service_queue_request_configured(service, source, receipt,
                        NULL, &request, NULL, registered_source, &item);
                }
            } else {
                result = service_queue_request(service, source, receipt,
                                               journal_config_path, &request, &item);
            }
            accepted = MAX(accepted, item.accepted_sequence);
            published = MAX(published, item.published_sequence);
            const uint8_t empty_digest[32] = {0};
            if (result && path_backed && item.status == LATCD_STATUS_BAD_SOURCE &&
                memcmp(item.source_sha256, empty_digest, 32) &&
                memcmp(item.source_sha256, registered_source, 32)) {
                fprintf(stderr, "latcd: skipping journal %s: original ELF changed\n", name);
                skipped++;
            } else if (result) {
                failures++;
                snprintf(error, sizeof(error), "%s", item.message);
            } else {
                pthread_mutex_lock(&service->lock);
                LatcdJournalReceiptState *receipt_state =
                    g_new0(LatcdJournalReceiptState, 1);
                g_strlcpy(receipt_state->digest, digest,
                          sizeof(receipt_state->digest));
                memcpy(receipt_state->source_sha256, item.source_sha256, 32);
                g_hash_table_insert(service->journal_receipts,
                                    g_strdup(name), receipt_state);
                pthread_mutex_unlock(&service->lock);
                queued++;
            }
            }
        }
        if (source >= 0) close(source);
        if (receipt >= 0) close(receipt);
        if (directory >= 0) close(directory);
        if (failures) break;
    }
    if (root_dir) g_dir_close(root_dir);
    if (root >= 0) close(root);
    g_clear_error(&scan_error);
    g_free(root_path);

    response->accepted_sequence = accepted;
    response->published_sequence = published;
    if (failures) {
        response->status = LATCD_STATUS_IO_ERROR;
#ifdef CONFIG_LOONGARCH_NEW_WORLD
        snprintf(response->message, sizeof(response->message),
                 "receipts=%u keys=%llu queued=%u failures=%u: %s", count,
                 (unsigned long long)received, queued, failures,
                 error[0] ? error : "receipt admission failed");
#else
        snprintf(response->message, sizeof(response->message),
                 "receipts=%u keys=%llu queued=%u failures=%u: %.96s", count,
                 (unsigned long long)received, queued, failures,
                 error[0] ? error : "receipt admission failed");
#endif
        return -1;
    }
    snprintf(response->message, sizeof(response->message),
             "receipts=%u keys=%llu queued=%u skipped=%u", count,
             (unsigned long long)received, queued, skipped);
    return 0;
}

/* Do not read or admit a receipt while any producer can still write. */
static int admit_deferred_journals(const LatcdConfig *config, LatcdService *service,
    const uint8_t build[32], const uint8_t codegen[32], bool periodic,
    bool recover, LatcdResponseV2 *response)
{
    g_autofree char *dirty = g_build_filename(config->cache_dir,
                                              LATCD_DEFERRED_DIRTY, NULL);
    struct stat st;
    if (periodic && !recover && lstat(dirty, &st) && errno == ENOENT) return 1;
    int lease = latcd_journal_open_deferred_config(config->cache_dir, true);
    if (lease < 0 && errno == ENOENT && !recover) {
        g_autofree char *journals = g_build_filename(config->cache_dir, ".journals", NULL);
        if (lstat(journals, &st) && errno == ENOENT) return 0;
    }
    if (lease < 0) {
        bool busy = errno == EWOULDBLOCK;
        if (periodic && busy) return 1;
        response->status = busy ? LATCD_STATUS_BAD_REQUEST : LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message, busy ? "deferred key producers are still running" :
                  "cannot lease bound deferred configuration", sizeof(response->message));
        return -1;
    }
    int result = journal_queue_receipts(config, service, build, codegen, true, response);
    if (!result && unlink(dirty) && errno != ENOENT) {
        response->status = LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message, "cannot clear deferred journal admission marker",
                  sizeof(response->message));
        result = -1;
    }
    close(lease);
    return result;
}

static void admit_journal_receipts_periodically(
    const LatcdConfig *config, LatcdService *service,
    const uint8_t build[32], const uint8_t codegen[32],
    int64_t *last_admission, bool *had_error, bool *recover_deferred)
{
    int64_t now = g_get_monotonic_time();
    if (now - *last_admission < G_USEC_PER_SEC) return;

    LatcdResponseV2 admitted = {0};
    response_init(&admitted, 1);
    *last_admission = now;
    int result = config->deferred_auto ?
        admit_deferred_journals(config, service, build, codegen, true,
                                *recover_deferred, &admitted) :
        journal_queue_receipts(config, service, build, codegen, true, &admitted);
    if (result > 0) return;
    bool failed = result < 0;
    if (!failed) *recover_deferred = false;
    if (failed && !*had_error) {
        fprintf(stderr,
                "latcd: periodic journal admission failed: %s\n",
                admitted.message);
    } else if (!failed && *had_error) {
        fprintf(stderr, "latcd: periodic journal admission recovered\n");
    }
    *had_error = failed;
}

static int source_flush_state_locked(LatcdService *service,
                                     const char *source_key,
                                     LatcdSourceState *state,
                                     uint64_t target, uint64_t runtime_target)
{
    GHashTableIter iterator;
    gpointer value;
    bool pending = false;
    g_hash_table_iter_init(&iterator, service->static_barriers);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdStaticBarrier *barrier = value;
        if (!strcmp(barrier->source_key, source_key) &&
            barrier->first_sequence <= target) {
            if (barrier->failed) return -1;
            pending = true;
        }
    }
    if (pending) return 0;
    if (state && state->single_generation_evicted) return -1;
    if (state && state->single_generation_config_bound && state->single_generation_complete) {
        /* The worker may have withdrawn the index but not yet delivered its
         * eviction event under service->lock. Check the commit point under
         * cache_lock before acknowledging this generation. */
        uint8_t digest[32];
        LatSingleCurrent current;
        pthread_mutex_lock(&cache_lock);
        int directory = open(service->config->cache_dir,
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int module = -1;
        if (directory >= 0 && !hex_digest(source_key, digest) &&
            !lat_single_current_read(directory, digest, &current) &&
            current.sequence == state->single_generation_sequence &&
            !memcmp(current.config_sha256, state->single_generation_config, 32)) {
            module = lat_single_current_open_module(directory, digest, &current);
        }
        if (module >= 0) close(module);
        if (directory >= 0) close(directory);
        pthread_mutex_unlock(&cache_lock);
        if (module < 0) return -1;
    }
    if (!state || state->published_sequence >= runtime_target) return 1;
    if (state->failed_sequence >= runtime_target) return -1;
    return 0;
}

static void ready_static_group(LatcdService *service, int fd,
                               LatcdResponseV2 *response)
{
    LatcdStaticGroupEntry entries[LATCD_MAX_STATIC_GROUP];
    const int required = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    int seals = fcntl(fd, F_GET_SEALS);
    struct stat st;
    if (!service->single_generation || seals < 0 || (seals & required) != required ||
        fstat(fd, &st) || st.st_size <= 0 || st.st_size > (off_t)sizeof(entries) ||
        st.st_size % sizeof(entries[0])) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, "invalid or unsealed static precompile group",
                  sizeof(response->message));
        return;
    }
    ssize_t n;
    do {
        n = pread(fd, entries, st.st_size, 0);
    } while (n < 0 && errno == EINTR);
    if (n != st.st_size) {
        response->status = LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message, "cannot read static precompile group",
                  sizeof(response->message));
        return;
    }
    guint count = n / sizeof(entries[0]);
    uint32_t ready = 0;
    pthread_mutex_lock(&service->lock);
    int64_t now = g_get_monotonic_time();
    for (guint i = 0; i < service->queue->len; i++) {
        LatcdJob *job = g_ptr_array_index(service->queue, i);
        if (!job->single_static_requests) continue;
        for (guint j = 0; j < count; j++) {
            if (job->accepted_sequence == entries[j].accepted_sequence &&
                !memcmp(job->source_key, entries[j].source_sha256,
                        sizeof(entries[j].source_sha256))) {
                job->static_group_ready = true;
                job->flush_sequence = job->accepted_sequence;
                job->ready_at_us = 0;
                job->eligible_at_us = now;
                ready++;
                break;
            }
        }
    }
    if (ready) pthread_cond_broadcast(&service->ready);
    pthread_mutex_unlock(&service->lock);
}

static void flush_request_free(LatcdFlushRequest *flush)
{
    close(flush->client_fd);
    g_array_free(flush->targets, TRUE);
    g_free(flush);
}

static int prepare_flush_request(LatcdService *service, int source_fd,
                                  const LatcdRequestV2 *request,
                                  LatcdFlushRequest *flush)
{
    LatcdResponseV2 *response = &flush->response;
    response_init(response, request->request_id);
    char source_key[65] = {0};
    if (request->operation == LATCD_OP_FLUSH_SOURCE) {
        char error[sizeof(response->message)] = {0};
        if (hash_source(source_fd, service->config->max_input,
                        response->source_sha256, service->single_generation,
                        error, sizeof(error))) {
            response->status = LATCD_STATUS_BAD_SOURCE;
            g_strlcpy(response->message, error, sizeof(response->message));
            return -1;
        }
        digest_hex(response->source_sha256, source_key);
    }

    pthread_mutex_lock(&service->lock);
    flush->targets = g_array_new(FALSE, FALSE, sizeof(LatcdFlushTarget));
    GHashTableIter states;
    gpointer key, value;
    g_hash_table_iter_init(&states, service->source_states);
    while (g_hash_table_iter_next(&states, &key, &value)) {
        LatcdSourceState *state = value;
        if (request->operation == LATCD_OP_FLUSH_SOURCE &&
            strcmp(key, source_key)) continue;
        if (request->operation == LATCD_OP_FLUSH_ALL && state->single_generation_evicted) continue;
        LatcdFlushTarget target = {
            .sequence = state->accepted_sequence,
            .runtime_sequence = state->runtime_accepted_sequence,
        };
        g_strlcpy(target.source_key, key, sizeof(target.source_key));
        g_array_append_val(flush->targets, target);
        response->accepted_sequence = MAX(response->accepted_sequence,
                                           target.sequence);
    }
    GHashTableIter active_iterator;
    gpointer active_value;
    int64_t now = g_get_monotonic_time();
    g_hash_table_iter_init(&active_iterator, service->active);
    while (g_hash_table_iter_next(&active_iterator, NULL, &active_value)) {
        LatcdJob *job = active_value;
        if (request->operation == LATCD_OP_FLUSH_ALL ||
            !strcmp(job->source_key, source_key)) {
            job->flush_sequence = job->accepted_sequence;
            job->ready_at_us = 0;
            job->eligible_at_us = now;
        }
    }
    if (service->deferred) {
        GHashTableIter deferred_iterator;
        gpointer deferred_value;
        g_hash_table_iter_init(&deferred_iterator, service->deferred);
        while (g_hash_table_iter_next(&deferred_iterator, NULL,
                                      &deferred_value)) {
            LatcdJob *job = deferred_value;
            if (request->operation == LATCD_OP_FLUSH_ALL ||
                !strcmp(job->source_key, source_key)) {
                job->ready_at_us = 0;
                job->eligible_at_us = now;
            }
        }
        schedule_ready_deferred_locked(service);
    }
    pthread_cond_broadcast(&service->ready);
    if (compile_timing_enabled()) {
        fprintf(stderr,
                "latcd: timing flush event=request request=%" PRIu64
                " operation=%u targets=%u accepted_sequence=%" PRIu64
                " monotonic_us=%" PRIi64 "\n",
                request->request_id, request->operation, flush->targets->len,
                response->accepted_sequence, now);
    }
    pthread_mutex_unlock(&service->lock);
    return 0;
}

static int flush_request_state_locked(LatcdService *service,
                                      LatcdFlushRequest *flush)
{
    int result = 1;
    flush->response.published_sequence = 0;
    for (guint i = 0; i < flush->targets->len; i++) {
        LatcdFlushTarget *target = &g_array_index(flush->targets,
                                                  LatcdFlushTarget, i);
        LatcdSourceState *state = g_hash_table_lookup(service->source_states,
                                                       target->source_key);
        int current = source_flush_state_locked(service, target->source_key,
            state, target->sequence, target->runtime_sequence);
        if (state) {
            flush->response.published_sequence = MAX(
                flush->response.published_sequence,
                current > 0 ? target->sequence : state->published_sequence);
        }
        if (current < 0) return -1;
        if (!current) result = 0;
    }
    return result;
}

static void finish_flush_requests(LatcdService *service, GPtrArray *pending,
                                   bool stopping)
{
    for (guint i = 0; i < pending->len;) {
        LatcdFlushRequest *flush = g_ptr_array_index(pending, i);
        struct pollfd peer = {.fd = flush->client_fd, .events = POLLIN};
        bool disconnected = poll(&peer, 1, 0) > 0 &&
            (peer.revents & (POLLHUP | POLLERR | POLLNVAL));
        pthread_mutex_lock(&service->lock);
        int state = flush_request_state_locked(service, flush);
        pthread_mutex_unlock(&service->lock);
        if (!disconnected && !state && !stopping) {
            i++;
            continue;
        }
        LatcdResponseV2 *response = &flush->response;
        response->status = !state ? LATCD_STATUS_IO_ERROR :
                           state < 0 ? LATCD_STATUS_COMPILE_FAILED : LATCD_STATUS_OK;
        g_strlcpy(response->message, !state ? "latcd is stopping" :
            state < 0 ? "an accepted key set failed to compile" :
                        "all accepted key sets are published",
            sizeof(response->message));
        if (!disconnected) latcd_send_response(flush->client_fd, response, NULL, 0);
        if (compile_timing_enabled()) {
            fprintf(stderr,
                    "latcd: timing flush event=complete request=%" PRIu64
                    " status=%d all_published=%d published_sequence=%" PRIu64
                    " wall_ms=%" PRIi64 " monotonic_us=%" PRIi64 "\n",
                    response->request_id, response->status,
                    response->status == LATCD_STATUS_OK,
                    response->published_sequence,
                    elapsed_ms(flush->request_started_at_us),
                    g_get_monotonic_time());
        }
        g_ptr_array_remove_index_fast(pending, i);
        flush_request_free(flush);
    }
}

static int make_server(const char *path, char *error, size_t error_size)
{
    char *parent = g_path_get_dirname(path);
    struct stat parent_status;
    if (lstat(parent, &parent_status) || !S_ISDIR(parent_status.st_mode) ||
        parent_status.st_uid != geteuid() || (parent_status.st_mode & 0077)) {
        g_free(parent);
        return fail(error, error_size,
                    "socket directory must be private and user-owned");
    }
    g_free(parent);
    struct stat status;
    if (!lstat(path, &status)) {
        if (!S_ISSOCK(status.st_mode) || status.st_uid != geteuid() ||
            unlink(path)) {
            return fail(error, error_size, "refusing to replace socket path");
        }
    } else if (errno != ENOENT) {
        return fail(error, error_size, "cannot inspect socket path: %s",
                    strerror(errno));
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return fail(error, error_size, "cannot create socket: %s",
                    strerror(errno));
    }
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    int directory_fd;
    if (latcd_socket_address(path, &address, &directory_fd, error, error_size)) {
        close(fd);
        return -1;
    }
    mode_t old_mask = umask(0077);
    int result = bind(fd, (const void *)&address, sizeof(address));
    int bind_error = errno;
    if (directory_fd >= 0) close(directory_fd);
    errno = bind_error;
    umask(old_mask);
    if (result || listen(fd, 64)) {
        fail(error, error_size, "cannot listen on %s: %s", path,
             strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

static int peer_is_current_user(int fd);

static char *precompile_guest_path(const LatcdConfig *config, int source_fd,
                                   char *error, size_t error_size)
{
    if (!config->x86_rootfs || !*config->x86_rootfs) {
        fail(error, error_size,
             "precompile requires latcd --x86-rootfs");
        return NULL;
    }
    char *rootfs = realpath(config->x86_rootfs, NULL);
    char descriptor[64];
    snprintf(descriptor, sizeof(descriptor), "/proc/self/fd/%d", source_fd);
    char *source = realpath(descriptor, NULL);
    if (!rootfs || !source) {
        fail(error, error_size, "cannot resolve precompile source: %s",
             strerror(errno));
        g_free(rootfs);
        g_free(source);
        return NULL;
    }
    size_t root_length = strlen(rootfs);
    if (strncmp(source, rootfs, root_length) ||
        (source[root_length] && source[root_length] != '/')) {
        fail(error, error_size,
             "precompile source is outside configured x86 rootfs");
        g_free(rootfs);
        g_free(source);
        return NULL;
    }
    char *guest = g_strdup(source[root_length] ? source + root_length : "/");
    g_free(rootfs);
    g_free(source);
    return guest;
}

static bool offline_enabled(const LatcdConfig *config)
{
    const char *selection = getenv("LATC_TBSET_SELECTION");
    /* Match the planned-module defaults in compile-aot-v2-module.sh. */
    const char *write_cfg = getenv("LATC_WRITE_PLAN_CFG");
    if (!write_cfg || !*write_cfg) write_cfg = getenv("LATC_REUSE_PLAN_CFG");
    return config->flush_only && single_generation_enabled() &&
        latcd_offline_cfg_reuse_enabled() &&
        (!write_cfg || !*write_cfg || !strcmp(write_cfg, "1")) &&
        g_strcmp0(selection, "exact") && g_strcmp0(selection, "exact-static");
}

static int offline_spawn(LatcdOfflinePlan *plan, const LatcdConfig *config,
                          const char *source, const char *effective,
                          uint32_t cfg_threads, char *line, size_t size)
{
    const char *batch = getenv("LATC_TBPLAN_BATCH_SIZE");
    const char *selection = getenv("LATC_TBSET_SELECTION");
    const char *closure = getenv("LATC_TBSET_CLOSURE_LIMIT");
    g_autofree char *lib = g_strdup_printf("LD_LIBRARY_PATH=%s", config->runtime_dir);
    g_autofree char *tmp = g_strdup_printf("TMPDIR=%s", plan->directory);
    g_autofree char *select_env = g_strdup_printf("LATC_TBSET_SELECTION=%s",
        selection && *selection ? selection : "bounded");
    g_autofree char *closure_env = g_strdup_printf("LATC_TBSET_CLOSURE_LIMIT=%s",
        closure && *closure ? closure : "20000");
    const char *env[11] = {"PATH=/usr/bin:/bin", "LANG=C", "LC_ALL=C", lib,
        tmp, select_env, closure_env, "LATC_WRITE_PLAN_CFG=1"};
    unsigned env_count = 8;
    if (getenv("LATCD_COMPILE_TIMING")) env[env_count++] = "LATC_COMPILE_TIMING=1";
    if (getenv("LATC_TBSET_EXPAND_FUNCTIONS")) env[env_count++] = "LATC_TBSET_EXPAND_FUNCTIONS=1";
    char cfg_budget[16];
    snprintf(cfg_budget, sizeof(cfg_budget), "%u", cfg_threads);
    const char *argv[] = {config->compiler, "plan-offline-tbset", source,
        plan->canonical, plan->output, plan->raw, "--translation-config", effective,
        "--batch-size", batch ? batch : "262144", "--gate-timeout-ms",
        G_STRINGIFY(LATCD_OFFLINE_GATE_MS), cfg_threads > 1 ? "--cfg-workers" : NULL,
        cfg_budget, NULL};
    int gate[2], ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, gate)) return -1;
    if (pipe2(ready, O_CLOEXEC)) {
        close(gate[0]);
        close(gate[1]);
        return -1;
    }
    pid_t daemon = getpid();
    plan->child = fork();
    if (!plan->child) {
        if (setpgid(0, 0) || prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != daemon ||
            dup2(gate[1], STDIN_FILENO) < 0 ||
            dup2(ready[1], STDOUT_FILENO) < 0) _exit(126);
        compiler_limits(config);
        execve(config->compiler, (char *const *)argv, (char *const *)env);
        _exit(127);
    }
    plan->gate = gate[0];
    close(gate[1]);
    close(ready[1]);
    ssize_t length = 0;
    if (plan->child > 0) {
        setpgid(plan->child, plan->child);
        int64_t deadline = g_get_monotonic_time() + LATCD_OFFLINE_ANALYSIS_US;
        struct pollfd fds[] = {{.fd = plan->client, .events = POLLIN},
                               {.fd = ready[0], .events = POLLIN}};
        while (!stop_requested && g_get_monotonic_time() < deadline) {
            int result = poll(fds, G_N_ELEMENTS(fds), 200);
            if (result < 0 && errno == EINTR) continue;
            if (result < 0 || fds[0].revents) break;
            if (fds[1].revents) {
                length = read(ready[0], line, size - 1);
                break;
            }
        }
    }
    close(ready[0]);
    if (length <= 0) return -1;
    line[length] = '\0';
    return 0;
}

static void offline_prepare_worker(gpointer data, gpointer user_data)
{
    (void)user_data;
    LatcdPrecompileRequest *work = data;
    LatcdService *service = work->service;
    const LatcdConfig *config = work->config;
    LatcdOfflinePlan *plan = g_new0(LatcdOfflinePlan, 1);
    plan->gate = -1;
    plan->client = work->client_fd;
    plan->reserved = &service->offline_busy;
    plan->preparing = service;
    LatcdResponseV2 response;
    response_init(&response, work->request_id);
    LatcdEffectiveConfig effective = {0};
    g_autofree char *config_path = NULL;
    int raw = -1;
    if (configured_request_identity(service, work->config_fd, &effective, &response)) goto done;
    response.status = LATCD_STATUS_COMPILE_FAILED;
    if (stop_requested || validate_toolchain(config, response.message, sizeof(response.message))) goto done;
    plan->directory = g_build_filename(config->cache_dir, ".tmp", "offline-XXXXXX", NULL);
    if (!g_mkdtemp(plan->directory)) {
        g_clear_pointer(&plan->directory, g_free);
        goto done;
    }
    if (snapshot_source(work->source_fd, plan->directory, config->max_input, &plan->snapshot,
                        plan->source, &plan->source_identity, NULL, response.message,
                        sizeof(response.message))) goto done;
    memcpy(plan->config, effective.digest, 32);
    gsize size;
    const void *bytes = g_bytes_get_data(effective.bytes, &size);
    config_path = write_single_temp(plan->directory, "effective-XXXXXX", bytes, size,
                                    false, response.message, sizeof(response.message));
    if (!config_path) goto done;
    plan->raw = g_build_filename(plan->directory, "raw.tbset", NULL);
    plan->canonical = g_build_filename(plan->directory, "canonical.tbset", NULL);
    plan->output = g_build_filename(plan->directory, "plan", NULL);
    char ready[128];
    if (compile_timing_enabled()) {
        fprintf(stderr, "latcd: timing offline CFG threads=%u\n", work->offline_cfg_threads);
    }
    if (offline_spawn(plan, config, plan->snapshot, config_path, work->offline_cfg_threads,
                      ready, sizeof(ready))) goto done;
    const char *prefix = "static_tb_keys=";
    if (!g_str_has_prefix(ready, prefix)) goto done;
    char *end;
    uint64_t count = g_ascii_strtoull(ready + strlen(prefix), &end, 10);
    if (!count || count > LAT_AOT_V2_TBSET_RECORD_LIMIT || strcmp(end, "\n")) goto done;
    if (chmod(plan->raw, 0400)) goto done;
    raw = open(plan->raw, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (raw < 0 || fstat(raw, &plan->raw_identity) || !S_ISREG(plan->raw_identity.st_mode)) goto done;
    plan->expires = g_get_monotonic_time() + LATCD_OFFLINE_GATE_MS * INT64_C(1000);
    response.status = LATCD_STATUS_OK;
    memcpy(response.source_sha256, plan->source, 32);
    g_strchomp(ready);
    g_strlcpy(response.message, ready, sizeof(response.message));
    pthread_mutex_lock(&service->lock);
    /* The child is parked until its admitted job takes the CFG. */
    offline_release_cfg_locked(service);
    plan->preparing = NULL;
    if (!latcd_send_response_fd(plan->client, &response, raw, NULL, 0)) {
        service->offline_plan = plan;
        plan = NULL;
    }
    pthread_mutex_unlock(&service->lock);
done:
    if (raw >= 0) close(raw);
    int failed_client = -1;
    if (plan && response.status != LATCD_STATUS_OK) {
        if (!response.message[0]) g_strlcpy(response.message, "offline discovery unavailable", sizeof(response.message));
        failed_client = plan->client;
        plan->client = -1;
    }
    /* Do not let the client start fallback work until the reservation is free. */
    offline_plan_free(plan);
    if (failed_client >= 0) {
        latcd_send_response(failed_client, &response, NULL, 0);
        close(failed_client);
    }
    g_clear_pointer(&effective.bytes, g_bytes_unref);
    close(work->source_fd);
    close(work->config_fd);
    g_free(work);
}

static void offline_reap(LatcdService *service, bool shutting_down)
{
    pthread_mutex_lock(&service->lock);
    LatcdOfflinePlan *plan = service->offline_plan;
    if (plan) {
        int status;
        bool exited = waitpid(plan->child, &status, WNOHANG) == plan->child;
        if (exited) plan->child = 0;
        if (shutting_down || exited || !offline_plan_live(plan)) service->offline_plan = NULL;
        else plan = NULL;
    }
    pthread_mutex_unlock(&service->lock);
    offline_plan_free(plan);
}

static void precompile_request_worker(gpointer data, gpointer user_data)
{
    (void)user_data;
    LatcdPrecompileRequest *work = data;
    LatcdResponseV2 response;
    response_init(&response, work->request_id);
    bool configured = work->config_fd >= 0;
    char *guest = NULL;
    if (configured && configured_current_request(work->service, work->source_fd, -1,
                                                 work->config_fd, &response)) goto done;
    char error[sizeof(response.message)] = {0};
    guest = precompile_guest_path(work->config, work->source_fd, error, sizeof(error));
    if (guest && !configured && hash_source(work->source_fd, work->config->max_input,
                             response.source_sha256, false,
                             error, sizeof(error))) {
        g_free(guest);
        guest = NULL;
    }
    if (!configured && work->service->single_generation) {
        response.status = LATCD_STATUS_INVALID_MODULE;
        g_strlcpy(response.message, "single-generation cache requires effective configuration",
                  sizeof(response.message));
    } else if (guest && configured) {
        char source[65];
        digest_hex(response.source_sha256, source);
        uint32_t jobs = MIN(work->config->workers, LATCD_AUTO_WORKERS_MAX);
        uint64_t published;
        if (!latcd_run_precompile_configured(work->config->socket_path,
                work->config->x86_rootfs, work->config->compiler, guest, jobs,
                work->config_fd, source, &published) && published) {
            response.status = LATCD_STATUS_OK;
            response.accepted_sequence = published;
            response.published_sequence = published;
            g_strlcpy(response.message, "configured precompile published",
                      sizeof(response.message));
        } else {
            response.status = LATCD_STATUS_COMPILE_FAILED;
            g_strlcpy(response.message, "configured precompile did not publish all requested keys",
                      sizeof(response.message));
        }
    } else if (guest) {
        char *executable = g_file_read_link("/proc/self/exe", NULL);
        char jobs[16];
        snprintf(jobs, sizeof(jobs), "%u",
                 MIN(work->config->workers, LATCD_AUTO_WORKERS_MAX));
        char *arguments[] = {
            executable, (char *)"--precompile",
            (char *)"--socket", (char *)work->config->socket_path,
            (char *)"--x86-rootfs", (char *)work->config->x86_rootfs,
            (char *)"--latc", (char *)work->config->compiler,
            (char *)"--jobs", jobs, guest, NULL,
        };
        gint wait_status = 0;
        gchar *standard_error = NULL;
        GError *gerror = NULL;
        bool spawned = executable && g_spawn_sync(
            NULL, arguments, NULL, G_SPAWN_STDOUT_TO_DEV_NULL,
            NULL, NULL, NULL, &standard_error, &wait_status, &gerror);
        if (spawned && LATCD_SPAWN_CHECK_EXIT_STATUS(wait_status, &gerror)) {
            response.status = LATCD_STATUS_OK;
            g_strlcpy(response.message, "precompile published",
                      sizeof(response.message));
        } else {
            response.status = LATCD_STATUS_COMPILE_FAILED;
            g_strlcpy(response.message,
                      gerror ? gerror->message :
                      (standard_error && *standard_error ? standard_error :
                       "precompile failed"),
                      sizeof(response.message));
        }
        g_clear_error(&gerror);
        g_free(standard_error);
        g_free(executable);
    } else {
        response.status = LATCD_STATUS_BAD_SOURCE;
        g_strlcpy(response.message, error[0] ? error : "bad source",
                  sizeof(response.message));
    }
done:
    if (configured) close(work->config_fd);
    latcd_send_response(work->client_fd, &response, NULL, 0);
    close(work->source_fd);
    close(work->client_fd);
    g_free(guest);
    g_free(work);
    atomic_fetch_sub(&active_precompiles, 1);
}

static int run_once(const LatcdConfig *config)
{
    char error[256] = {0};
    int server = make_server(config->socket_path, error, sizeof(error));
    if (server < 0) {
        fprintf(stderr, "latcd: %s\n", error);
        return 1;
    }
    int client;
    do {
        client = accept4(server, NULL, NULL, SOCK_CLOEXEC);
    } while (client < 0 && errno == EINTR);
    LatcdRequestV2 request = {0};
    int source = -1;
    int tbset = -1;
    LatcdResponseV2 response = {
        .magic = LATCD_RESPONSE_MAGIC,
        .version = LATCD_PROTOCOL_VERSION,
        .size = sizeof(response),
    };
    if (client < 0 || !peer_is_current_user(client) ||
        latcd_receive_request(client, &request, &source, &tbset,
                              error, sizeof(error))) {
        response.status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response.message, error[0] ? error : "accept failed",
                  sizeof(response.message));
    } else if (request.operation != LATCD_OP_SUBMIT_KEYS &&
               request.operation != LATCD_OP_SUBMIT_STATIC_KEYS) {
        response.request_id = request.request_id;
        response.status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response.message, "flush requires --serve mode",
                  sizeof(response.message));
    } else {
        response.request_id = request.request_id;
        process_request(config, source, tbset,
                        request.operation == LATCD_OP_SUBMIT_STATIC_KEYS,
                        &response);
    }
    if (client >= 0) {
        latcd_send_response(client, &response, NULL, 0);
        close(client);
    }
    if (source >= 0) {
        close(source);
    }
    if (tbset >= 0) {
        close(tbset);
    }
    close(server);
    unlink(config->socket_path);
    return response.status == LATCD_STATUS_OK ? 0 : 1;
}

static int peer_is_current_user(int fd)
{
    struct ucred credentials;
    socklen_t size = sizeof(credentials);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) &&
           size == sizeof(credentials) && credentials.uid == geteuid();
}

static int journal_build_id(uint8_t build[32])
{
    return strlen(LATC_BUILD_ID) == 64 ? hex_digest(LATC_BUILD_ID, build) : -1;
}

static void register_journal(const LatcdConfig *config, int source, int config_fd,
                              const LatcdRequestV2 *request, LatcdResponseV2 *response,
                              int *directory_fd)
{
    *directory_fd = -1;
    response_init(response, request->request_id);
    if (single_generation_enabled()) {
        LatcdEffectiveConfig effective = {0};
        if (read_single_request_config(config_fd, &effective, response->message,
                                       sizeof(response->message))) {
            response->status = LATCD_STATUS_BAD_REQUEST;
            return;
        }
        g_bytes_unref(effective.bytes);
    }
    uint8_t build[32], codegen[32];
    char error[sizeof(response->message)] = {0};
    char *temporary = g_build_filename(config->cache_dir, ".tmp", NULL);
    char *snapshot = NULL;
    expected_codegen_id(codegen);
    if (journal_build_id(build) || snapshot_source(source, temporary, config->max_input,
            &snapshot, response->source_sha256, NULL, NULL, error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_SOURCE;
    } else {
        char stream[33];
        int result;
        if (request->operation == LATCD_OP_REGISTER_JOURNAL_CAPABILITY) {
            result = latcd_journal_register_capability(config->cache_dir, snapshot,
                response->source_sha256, build, codegen, config_fd, request->sequence,
                config->max_cache_bytes, stream, directory_fd, error, sizeof(error));
        } else {
            result = latcd_journal_register(config->cache_dir, snapshot, response->source_sha256,
                build, codegen, config_fd, request->sequence, config->max_cache_bytes,
                stream, error, sizeof(error));
        }
        if (result) {
            response->status = LATCD_STATUS_BAD_REQUEST;
        } else {
            g_strlcpy(response->message, stream, sizeof(response->message));
        }
    }
    if (snapshot) unlink(snapshot);
    g_free(snapshot);
    g_free(temporary);
    if (response->status != LATCD_STATUS_OK)
        g_strlcpy(response->message, error[0] ? error : "journal registration failed",
                  sizeof(response->message));
}

static void append_journal(const LatcdConfig *config, int source, int config_fd,
                           const LatcdRequestV2 *request,
                           LatcdResponseV2 *response)
{
    response_init(response, request->request_id);
    uint8_t build[32], codegen[32], source_sha[32];
    char error[sizeof(response->message)] = {0};
    LatTbKey key = { .guest_rva = request->sequence, .flags = 3 };
    uint64_t slot = 0;

    expected_codegen_id(codegen);
    if (journal_build_id(build) ||
        latcd_journal_append(config->cache_dir, request->request_id,
            source, config_fd, build, codegen, &key, source_sha, &slot,
            error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message,
                  error[0] ? error : "journal key append failed",
                  sizeof(response->message));
    } else {
        memcpy(response->source_sha256, source_sha, 32);
        g_strlcpy(response->message, "journal key committed",
                  sizeof(response->message));
    }
}

static int request_is_ready(int fd)
{
    struct pollfd request = { .fd = fd, .events = POLLIN };
    int result;
    do {
        result = poll(&request, 1, 1000);
    } while (result < 0 && errno == EINTR && !stop_requested);
    return result > 0 && (request.revents & POLLIN);
}

static void discard_single_staging(const char *temporary)
{
    GDir *directory = g_dir_open(temporary, 0, NULL);
    if (!directory) {
        return;
    }
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        const char *prefix = "single-stage-";
        if (!g_str_has_prefix(name, prefix) || strlen(name) != strlen(prefix) + 6) {
            continue;
        }
        g_autofree char *stage = g_build_filename(temporary, name, NULL);
        struct stat st;
        if (!lstat(stage, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
            !(st.st_mode & 0077)) {
            g_autofree char *module = g_build_filename(stage, "module.so", NULL);
            unlink(module);
            rmdir(stage);
        }
    }
    g_dir_close(directory);
}

static int run_service(const LatcdConfig *config)
{
    char error[256] = {0};
    char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
    if (ensure_private_directory(config->cache_dir, error, sizeof(error)) ||
        ensure_private_directory(temporary_dir, error, sizeof(error))) {
        fprintf(stderr, "latcd: %s\n", error);
        g_free(temporary_dir);
        return 1;
    }
    /* No workers run while the exclusive cache owner recovers. Remove any
     * staging link before validating the publication's single-link module.
     */
    if (single_generation_enabled()) discard_single_staging(temporary_dir);
    recover_single_transactions(config, temporary_dir);
    g_free(temporary_dir);
    uint8_t journal_build[32], journal_codegen[32];
    unsigned recovered_journals;
    expected_codegen_id(journal_codegen);
    if (journal_build_id(journal_build) || latcd_journal_recover(config->cache_dir,
            journal_build, journal_codegen, config->max_cache_bytes,
            &recovered_journals, error, sizeof(error))) {
        fprintf(stderr, "latcd: journal recovery validation failed: %s\n", error);
        return 1;
    }
    if (recovered_journals)
    {
        fprintf(stderr, "latcd: recovered %u journal streams; receipt admission pending\n",
                recovered_journals);
    }
    int server = make_server(config->socket_path, error, sizeof(error));
    if (server < 0) {
        fprintf(stderr, "latcd: %s\n", error);
        return 1;
    }
    LatcdService service = {
        .config = config,
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .ready = PTHREAD_COND_INITIALIZER,
        .queue = g_ptr_array_new(),
        .active = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL),
        .running_sources = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, NULL),
        .negative = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          g_free),
        .source_states = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free),
        .static_barriers = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, g_free),
        .journal_receipts = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, g_free),
        .sessions = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                           g_free, session_free),
        .deferred = g_hash_table_new_full(g_str_hash, g_str_equal,
                                           g_free, NULL),
        .cold_paths = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, cold_path_free),
        .workers = g_new0(pthread_t, config->workers),
        .stopping = 0,
        .next_sequence = 0,
        .requests = 0,
        .queued = 0,
        .deduplicated = 0,
        .cache_hits = 0,
        .compiled = 0,
        .failed = 0,
        .negative_hits = 0,
        .queue_full = 0,
        .queued_bytes = 0,
        .session_attaches = 0,
        .session_heartbeats = 0,
        .session_detaches = 0,
        .session_leases_expired = 0,
        .session_close_events = 0,
        .sessions_active = 0,
        .sessions_closed = 0,
        .deferred_bytes = 0,
        .single_generation = single_generation_enabled(),
        .exclusive_worker = UINT32_MAX,
    };
    load_persisted_source_states(&service);
    load_single_generation_currents(&service);
    LatcdWorker *worker_args = g_new0(LatcdWorker, config->workers);
    uint32_t started_workers = 0;
    for (; started_workers < config->workers; started_workers++) {
        worker_args[started_workers] = (LatcdWorker) {
            .service = &service,
            .index = started_workers,
        };
        if (pthread_create(&service.workers[started_workers], NULL,
                           compiler_worker, &worker_args[started_workers])) {
            break;
        }
    }
    if (started_workers != config->workers) {
        fprintf(stderr, "latcd: cannot start compiler worker\n");
        pthread_mutex_lock(&service.lock);
        service.stopping = 1;
        pthread_cond_broadcast(&service.ready);
        pthread_mutex_unlock(&service.lock);
        for (uint32_t i = 0; i < started_workers; i++) {
            pthread_join(service.workers[i], NULL);
        }
        close(server);
        unlink(config->socket_path);
        g_free(worker_args);
        g_free(service.workers);
        g_ptr_array_free(service.queue, TRUE);
        g_hash_table_destroy(service.active);
        g_hash_table_destroy(service.running_sources);
        g_hash_table_destroy(service.negative);
        g_hash_table_destroy(service.source_states);
        g_hash_table_destroy(service.static_barriers);
        g_hash_table_destroy(service.journal_receipts);
        g_hash_table_destroy(service.deferred);
        g_hash_table_destroy(service.cold_paths);
        g_hash_table_destroy(service.sessions);
        return 1;
    }
    pthread_mutex_lock(&service.lock);
    write_stats_locked(&service);
    pthread_mutex_unlock(&service.lock);
    bool deferred = config->deferred_auto || config->deferred_config;
    bool recover_deferred = config->deferred_auto && recovered_journals;
    if (recovered_journals && !service.single_generation && !deferred) {
        LatcdResponseV2 recovered = {0};
        response_init(&recovered, 1);
        if (journal_queue_receipts(config, &service, journal_build,
                                   journal_codegen, true, &recovered)) {
            fprintf(stderr, "latcd: journal receipt admission failed: %s\n",
                    recovered.message);
            stop_requested = 1;
        } else {
            fprintf(stderr,
                    "latcd: journal receipt admission accepted=%" PRIu64
                    " published=%" PRIu64 " %s\n",
                    recovered.accepted_sequence, recovered.published_sequence,
                    recovered.message);
        }
    }
    struct sigaction action = { .sa_handler = signal_stop };
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    stop_requested = 0;
    GError *pool_error = NULL;
    GThreadPool *precompile_pool = g_thread_pool_new(
        precompile_request_worker, NULL, 1, FALSE, &pool_error);
    GThreadPool *offline_pool = offline_enabled(config) ?
        g_thread_pool_new(offline_prepare_worker, NULL, 1, TRUE, NULL) : NULL;
    if (!precompile_pool) {
        fprintf(stderr, "latcd: cannot start precompile worker: %s\n",
                pool_error ? pool_error->message : "unknown error");
        g_clear_error(&pool_error);
        stop_requested = 1;
    }
    int64_t last_activity = g_get_monotonic_time();
    int64_t last_journal_admission = last_activity;
    int64_t last_scratch_sweep = last_activity;
    bool journal_admission_error = false;
    struct pollfd channels[LATCD_MAX_CHANNELS + 1] = {
        { .fd = server, .events = POLLIN },
    };
    nfds_t channel_count = 1;
    GPtrArray *pending_flushes = g_ptr_array_new();
    while (!stop_requested) {
        int64_t now = g_get_monotonic_time();
        if (now - last_scratch_sweep >= 5 * G_USEC_PER_SEC) {
            sweep_compiler_scratch();
            last_scratch_sweep = now;
        }
        if (offline_pool) offline_reap(&service, false);
        finish_flush_requests(&service, pending_flushes, false);
        if (!service.single_generation && (!deferred || config->deferred_auto)) {
            admit_journal_receipts_periodically(
                config, &service, journal_build, journal_codegen,
                &last_journal_admission, &journal_admission_error, &recover_deferred);
        }
        pthread_mutex_lock(&service.lock);
        unsigned closed_sessions = session_sweep_locked(
            &service, g_get_monotonic_time());
        schedule_ready_deferred_locked(&service);
        pthread_mutex_unlock(&service.lock);
        if (closed_sessions) {
            fprintf(stderr, "latcd: closed %u idle session%s\n",
                    closed_sessions, closed_sessions == 1 ? "" : "s");
            release_cold_paths(&service, false, NULL);
            pthread_mutex_lock(&service.lock);
            schedule_ready_deferred_locked(&service);
            pthread_mutex_unlock(&service.lock);
        }
        int available = poll(channels, channel_count, 250);
        if (available < 0 && errno == EINTR) {
            continue;
        }
        if (available <= 0) {
            pthread_mutex_lock(&service.lock);
            bool busy = channel_count > 1 || pending_flushes->len || service.queue->len ||
                g_hash_table_size(service.running_sources) ||
                service.sessions_active || g_hash_table_size(service.deferred);
            pthread_mutex_unlock(&service.lock);
            busy |= atomic_load(&active_precompiles) || atomic_load(&service.offline_busy) ||
                (precompile_pool && g_thread_pool_unprocessed(precompile_pool));
            if (busy) last_activity = g_get_monotonic_time();
            if (config->idle_seconds &&
                g_get_monotonic_time() - last_activity >=
                (int64_t)config->idle_seconds * G_USEC_PER_SEC) {
                break;
            }
            continue;
        }
        for (nfds_t i = 1; i < channel_count;) {
            short events = channels[i].revents;
            if (!(events & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
                i++;
                continue;
            }
            LatcdRequestV2 request = {0};
            int source = -1, tbset = -1, effective = -1, reply = -1, directory = -1;
            if (!(events & POLLIN) || latcd_receive_request_with_config(
                    channels[i].fd, &request, &source, &tbset, &effective, &reply,
                    error, sizeof(error))) {
                close(channels[i].fd);
                channels[i] = channels[--channel_count];
                continue;
            }
            LatcdResponseV2 response;
            response_init(&response, request.request_id);
            if (request.operation == LATCD_OP_REGISTER_JOURNAL ||
                request.operation == LATCD_OP_REGISTER_JOURNAL_CAPABILITY) {
                register_journal(config, source, tbset, &request, &response, &directory);
            } else if (request.operation == LATCD_OP_APPEND_JOURNAL) {
                append_journal(config, source, tbset, &request, &response);
            } else if (request.operation == LATCD_OP_COLLECT_JOURNALS) {
                journal_queue_receipts(config, &service, journal_build,
                                       journal_codegen, false, &response);
            } else if (request.operation == LATCD_OP_SESSION_ATTACH ||
                       request.operation == LATCD_OP_SESSION_HEARTBEAT ||
                       request.operation == LATCD_OP_SESSION_DETACH) {
                pthread_mutex_lock(&service.lock);
                service_session_request_locked(&service, &request, &response);
                write_stats_locked(&service);
                pthread_mutex_unlock(&service.lock);
            } else if (request.operation == LATCD_OP_SUBMIT_SINGLE_KEYS ||
                       request.operation == LATCD_OP_SUBMIT_SINGLE_SESSION_KEYS) {
                configured_submit_request(&service, source, tbset, effective, &request, &response);
            } else if (request.operation != LATCD_OP_SUBMIT_KEYS &&
                       request.operation != LATCD_OP_SUBMIT_SESSION_KEYS) {
                response.status = LATCD_STATUS_BAD_REQUEST;
                g_strlcpy(response.message,
                          "channel only accepts runtime keys or journal operations",
                          sizeof(response.message));
            } else {
                service_queue_request(&service, source, tbset, NULL,
                                      &request, &response);
            }
            /* A client that abandons its reply must not block the service. */
            latcd_send_response_fd(reply, &response, directory, NULL, 0);
            if (directory >= 0) close(directory);
            close(reply);
            if (source >= 0) close(source);
            if (tbset >= 0) close(tbset);
            if (effective >= 0) close(effective);
            last_activity = g_get_monotonic_time();
            i++;
        }
        if (!(channels[0].revents & POLLIN)) {
            continue;
        }
        int client = accept4(server, NULL, NULL, SOCK_CLOEXEC);
        if (client < 0) {
            continue;
        }
        last_activity = g_get_monotonic_time();
        LatcdRequestV2 request = {0};
        LatcdResponseV2 response;
        response_init(&response, 0);
        int source = -1;
        int tbset = -1;
        int effective = -1;
        int directory = -1;
        bool handed_off = false;
        if (!peer_is_current_user(client) || !request_is_ready(client)) {
            response.status = LATCD_STATUS_BAD_REQUEST;
            g_strlcpy(response.message, "request user does not own latcd",
                      sizeof(response.message));
        } else if (latcd_receive_request_with_config(client, &request, &source,
                    &tbset, &effective, NULL, error, sizeof(error))) {
            response.status = LATCD_STATUS_BAD_REQUEST;
            g_strlcpy(response.message, error, sizeof(response.message));
        } else if (deferred && request.operation != LATCD_OP_HELLO &&
                   request.operation != LATCD_OP_FLUSH_ALL) {
            response_init(&response, request.request_id);
            response.status = LATCD_STATUS_BAD_REQUEST;
            g_strlcpy(response.message, "deferred key cache only accepts flush-all",
                      sizeof(response.message));
        } else if (request.operation == LATCD_OP_HELLO ||
                   request.operation == LATCD_OP_OPEN_CHANNEL) {
            response.request_id = request.request_id;
            g_strlcpy(response.message, LATC_BUILD_ID, sizeof(response.message));
            char *canonical = realpath(config->cache_dir, NULL);
            if (canonical) {
                GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
                g_checksum_update(checksum, (const guchar *)canonical, strlen(canonical));
                gsize size = sizeof(response.source_sha256);
                g_checksum_get_digest(checksum, response.source_sha256, &size);
                g_checksum_free(checksum);
                free(canonical);
            } else {
                response.status = LATCD_STATUS_IO_ERROR;
            }
            if (request.operation == LATCD_OP_OPEN_CHANNEL &&
                response.status == LATCD_STATUS_OK) {
                if (channel_count == LATCD_MAX_CHANNELS + 1) {
                    response.status = LATCD_STATUS_QUEUE_FULL;
                    g_strlcpy(response.message, "too many runtime channels",
                              sizeof(response.message));
                } else {
                    int flags = fcntl(client, F_GETFL);
                    if (flags < 0 || fcntl(client, F_SETFL, flags | O_NONBLOCK)) {
                        response.status = LATCD_STATUS_IO_ERROR;
                    } else if (!latcd_send_response(client, &response, NULL, 0)) {
                        channels[channel_count++] = (struct pollfd) {
                            .fd = client, .events = POLLIN,
                        };
                        handed_off = true;
                    }
                }
            }
        } else if (request.operation == LATCD_OP_MARK_SINGLE_SESSION_PATHS) {
            mark_cold_paths(&service, source, effective, &request, &response);
        } else if (request.operation == LATCD_OP_SUBMIT_SINGLE_KEYS ||
                   request.operation == LATCD_OP_SUBMIT_SINGLE_STATIC_KEYS ||
                   request.operation == LATCD_OP_SUBMIT_SINGLE_SESSION_KEYS ||
                   request.operation == LATCD_OP_REGISTER_SINGLE_SESSION_SOURCE) {
            response_init(&response, request.request_id);
            configured_submit_request(&service, source, tbset, effective, &request, &response);
        } else if (request.operation == LATCD_OP_SUBMIT_KEYS ||
                   request.operation == LATCD_OP_SUBMIT_SESSION_KEYS ||
                   request.operation == LATCD_OP_SUBMIT_STATIC_KEYS) {
            service_queue_request(&service, source, tbset, NULL, &request,
                                  &response);
        } else if (request.operation == LATCD_OP_REGISTER_JOURNAL ||
                   request.operation == LATCD_OP_REGISTER_JOURNAL_CAPABILITY) {
            register_journal(config, source, tbset, &request, &response, &directory);
        } else if (request.operation == LATCD_OP_APPEND_JOURNAL) {
            append_journal(config, source, tbset, &request, &response);
        } else if (request.operation == LATCD_OP_COLLECT_JOURNALS) {
            response_init(&response, request.request_id);
            journal_queue_receipts(config, &service, journal_build,
                                   journal_codegen, false, &response);
        } else if (request.operation == LATCD_OP_SESSION_ATTACH ||
                   request.operation == LATCD_OP_SESSION_HEARTBEAT ||
                   request.operation == LATCD_OP_SESSION_DETACH) {
            pthread_mutex_lock(&service.lock);
            service_session_request_locked(&service, &request, &response);
            write_stats_locked(&service);
            pthread_mutex_unlock(&service.lock);
        } else if (request.operation == LATCD_OP_PRECOMPILE_SOURCE ||
                   request.operation == LATCD_OP_PRECOMPILE_SINGLE_SOURCE) {
            LatcdPrecompileRequest *work = g_new0(
                LatcdPrecompileRequest, 1);
            if (work) {
                *work = (LatcdPrecompileRequest) {
                    .config = config,
                    .service = &service,
                    .client_fd = client,
                    .source_fd = source,
                    .config_fd = effective,
                    .request_id = request.request_id,
                };
                atomic_fetch_add(&active_precompiles, 1);
                if (g_thread_pool_push(precompile_pool, work, NULL)) {
                    handed_off = true;
                } else {
                    atomic_fetch_sub(&active_precompiles, 1);
                    g_free(work);
                    response.status = LATCD_STATUS_QUEUE_FULL;
                    g_strlcpy(response.message,
                              "cannot queue precompile request",
                              sizeof(response.message));
                }
            } else {
                response.status = LATCD_STATUS_QUEUE_FULL;
                g_strlcpy(response.message, "out of memory",
                          sizeof(response.message));
            }
        } else if (request.operation == LATCD_OP_PREPARE_OFFLINE_PLAN) {
            response_init(&response, request.request_id);
            if (!offline_pool || atomic_exchange(&service.offline_busy, true)) {
                response.status = LATCD_STATUS_QUEUE_FULL;
                g_strlcpy(response.message, "offline preparation slot unavailable",
                          sizeof(response.message));
            } else {
                pthread_mutex_lock(&service.lock);
                uint32_t online = online_cpu_count();
                uint32_t running = running_compiler_threads_locked(&service);
                uint32_t reserved = running < online ?
                    MIN(online - running, CLAMP(request.sequence, UINT64_C(1),
                                                 LATCD_OFFLINE_CFG_MAX_THREADS)) : 0;
                service.offline_cfg_threads = reserved;
                if (reserved) {
                    LatcdPrecompileRequest *work = g_new(LatcdPrecompileRequest, 1);
                    *work = (LatcdPrecompileRequest) {
                        .config = config, .service = &service, .client_fd = client,
                        .source_fd = source, .config_fd = effective,
                        .request_id = request.request_id, .offline_cfg_threads = reserved,
                    };
                    handed_off = g_thread_pool_push(offline_pool, work, NULL);
                    if (!handed_off) g_free(work);
                }
                if (!handed_off) {
                    offline_release_cfg_locked(&service);
                    atomic_store(&service.offline_busy, false);
                    response.status = LATCD_STATUS_QUEUE_FULL;
                    g_strlcpy(response.message, "offline preparation budget unavailable",
                              sizeof(response.message));
                }
                pthread_mutex_unlock(&service.lock);
            }
        } else if (request.operation == LATCD_OP_READY_STATIC_GROUP) {
            response_init(&response, request.request_id);
            ready_static_group(&service, source, &response);
        } else {
            response_init(&response, request.request_id);
            if (pending_flushes->len >= LATCD_MAX_FLUSHES) {
                response.status = LATCD_STATUS_QUEUE_FULL;
                g_strlcpy(response.message, "too many pending flush requests",
                          sizeof(response.message));
            } else if (deferred && admit_deferred_journals(config, &service,
                       journal_build, journal_codegen, false, false, &response)) {
                /* Collection requires quiescent producers. */
            } else if (service.single_generation &&
                       journal_queue_receipts(config, &service, journal_build,
                                              journal_codegen, true, &response)) {
                /* Never freeze a generation that missed a committed journal. */
            } else if (flush_cold_paths(&service, source, &request, &response)) {
                /* Report path admission failures before waiting for compilation. */
            } else {
                LatcdFlushRequest *flush = g_new0(LatcdFlushRequest, 1);
                flush->client_fd = client;
                flush->request_started_at_us = g_get_monotonic_time();
                int flags = fcntl(client, F_GETFL);
                if (flags < 0 || fcntl(client, F_SETFL, flags | O_NONBLOCK)) {
                    response.status = LATCD_STATUS_IO_ERROR;
                    g_strlcpy(response.message, "cannot make flush reply nonblocking",
                              sizeof(response.message));
                    g_free(flush);
                } else if (prepare_flush_request(&service, source, &request, flush)) {
                    response = flush->response;
                    g_free(flush);
                } else {
                    g_ptr_array_add(pending_flushes, flush);
                    if (source >= 0) close(source);
                    handed_off = true;
                }
            }
        }
        if (handed_off) continue;
        if (directory >= 0) latcd_send_response_fd(client, &response, directory, NULL, 0);
        else latcd_send_response(client, &response, NULL, 0);
        if (directory >= 0) close(directory);
        if (source >= 0) {
            close(source);
        }
        if (tbset >= 0) {
            close(tbset);
        }
        if (effective >= 0) close(effective);
        close(client);
    }
    for (nfds_t i = 1; i < channel_count; i++) {
        close(channels[i].fd);
    }
    close(server);
    unlink(config->socket_path);
    finish_flush_requests(&service, pending_flushes, true);
    g_ptr_array_free(pending_flushes, TRUE);
    if (precompile_pool) {
        g_thread_pool_free(precompile_pool, FALSE, TRUE);
    }
    if (offline_pool) {
        stop_requested = 1;
        g_thread_pool_free(offline_pool, FALSE, TRUE);
        offline_reap(&service, true);
    }
    pthread_mutex_lock(&service.lock);
    service.stopping = 1;
    for (guint i = 0; i < service.queue->len; i++) {
        LatcdJob *job = g_ptr_array_index(service.queue, i);
        g_hash_table_remove(service.active, job->key);
        job_free(job);
    }
    g_ptr_array_set_size(service.queue, 0);
    service.queued_bytes = 0;
    pthread_cond_broadcast(&service.ready);
    pthread_mutex_unlock(&service.lock);
    for (uint32_t i = 0; i < config->workers; i++) {
        if (compiler_process_groups[i] > 0) {
            kill(-compiler_process_groups[i], SIGTERM);
        }
    }
    for (uint32_t i = 0; i < config->workers; i++) {
        pthread_join(service.workers[i], NULL);
    }
    pthread_mutex_lock(&service.lock);
    write_stats_locked(&service);
    deferred_clear_locked(&service);
    pthread_mutex_unlock(&service.lock);
    for (guint i = 0; i < service.queue->len; i++) {
        job_free(g_ptr_array_index(service.queue, i));
    }
    g_ptr_array_free(service.queue, TRUE);
    g_hash_table_destroy(service.active);
    g_hash_table_destroy(service.running_sources);
    g_hash_table_destroy(service.negative);
    g_hash_table_destroy(service.source_states);
    g_hash_table_destroy(service.static_barriers);
    g_hash_table_destroy(service.journal_receipts);
    g_hash_table_destroy(service.deferred);
    g_hash_table_destroy(service.cold_paths);
    g_hash_table_destroy(service.sessions);
    g_free(worker_args);
    g_free(service.workers);
    pthread_cond_destroy(&service.ready);
    pthread_mutex_destroy(&service.lock);
    return 0;
}

static int run_client_request(const char *socket_path, uint32_t operation,
                              const char *source_path,
                              const char *tbset_path, uint32_t priority)
{
    int source = source_path ? open(source_path, O_RDONLY | O_CLOEXEC) : -1;
    int tbset = tbset_path ? open(tbset_path, O_RDONLY | O_CLOEXEC) : -1;
    int client = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    int expected_fds = operation == LATCD_OP_SUBMIT_KEYS ? 2 :
                       operation == LATCD_OP_FLUSH_SOURCE ? 1 : 0;
    if ((expected_fds >= 1 && source < 0) ||
        (expected_fds == 2 && tbset < 0) || client < 0) {
        fprintf(stderr, "latcd: cannot open request input: %s\n",
                strerror(errno));
        if (source >= 0) close(source);
        if (tbset >= 0) close(tbset);
        if (client >= 0) close(client);
        return 1;
    }
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    int directory_fd;
    char address_error[256];
    if (latcd_socket_address(socket_path, &address, &directory_fd,
                             address_error, sizeof(address_error))) {
        fprintf(stderr, "latcd: %s\n", address_error);
        if (source >= 0) close(source);
        if (tbset >= 0) close(tbset);
        close(client);
        return 1;
    }
    int connected = connect(client, (const void *)&address, sizeof(address));
    int connect_error = errno;
    if (directory_fd >= 0) close(directory_fd);
    errno = connect_error;
    if (connected) {
        fprintf(stderr, "latcd: cannot connect: %s\n", strerror(errno));
        if (source >= 0) close(source);
        if (tbset >= 0) close(tbset);
        close(client);
        return 1;
    }
    LatcdRequestV2 request = {
        .magic = LATCD_REQUEST_MAGIC,
        .version = LATCD_PROTOCOL_VERSION,
        .size = sizeof(request),
        .priority = priority,
        .operation = operation,
        .request_id = ((uint64_t)getpid() << 32) ^ g_get_monotonic_time(),
    };
    char error[256] = {0};
    LatcdResponseV2 response;
    int result = latcd_send_request(client, source, tbset, &request, error,
                                    sizeof(error)) ||
                 latcd_receive_response(client, &response, error,
                                        sizeof(error));
    if (result) {
        fprintf(stderr, "latcd: %s\n", error);
    } else {
        char hex[65];
        digest_hex(response.source_sha256, hex);
        printf("status=%d\nrequest_id=%" PRIu64
               "\naccepted_sequence=%" PRIu64
               "\npublished_sequence=%" PRIu64
               "\nsource_sha256=%s\n%s\n",
               response.status, response.request_id,
               response.accepted_sequence, response.published_sequence,
               hex, response.message);
        result = response.status != LATCD_STATUS_OK;
    }
    if (source >= 0) close(source);
    if (tbset >= 0) close(tbset);
    close(client);
    return result;
}

static int register_pe_source(const LatcdConfig *config, const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int dir = -1;
    int result = 1;
    struct stat before, after, cache;
    uint8_t digest[32], build[32];
    LatSingleCurrent current;
    char error[256] = {0};
    if (fd < 0 || fstat(fd, &before) || !trusted_pe_source_stat(&before) ||
        !lat_pe_image_has_magic_fd_v2(fd)) {
        fail(error, sizeof(error), "source must be an owned, read-only PE file with one link");
        goto out;
    }
    dir = open(config->cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0 || fstat(dir, &cache) || cache.st_uid != geteuid() || (cache.st_mode & 0077)) {
        fail(error, sizeof(error), "cache must be an existing private directory owned by this user");
        goto out;
    }
    if (hash_source(fd, config->max_input, digest, false, error, sizeof(error))) goto out;
    if (journal_build_id(build) || lat_single_current_read(dir, digest, &current) ||
        memcmp(current.build_id, build, sizeof(build))) {
        fail(error, sizeof(error), "no compatible current module for this PE source digest");
        goto out;
    }
    if (fstat(fd, &after) || !metadata_equal(&before, &after)) {
        fail(error, sizeof(error), "PE source changed while registering");
        goto out;
    }
    if (!publish_file_identity(config, false, &after, digest)) {
        fail(error, sizeof(error), "cannot publish PE source identity");
        goto out;
    }
    result = 0;
out:
    if (fd >= 0) close(fd);
    if (dir >= 0) close(dir);
    if (result) fprintf(stderr, "latcd: %s\n", error);
    return result;
}

static void usage(const char *name)
{
    fprintf(stderr,
            "usage:\n"
            "  %s --once --socket PATH --cache-dir DIR --latc PATH"
            " --runner PATH --runtime-dir DIR [--max-input BYTES]\n"
            "  %s --serve --socket PATH --cache-dir DIR --latc PATH"
            " --runner PATH --runtime-dir DIR [--stats PATH]"
            " [--x86-rootfs DIR]"
            " [--max-jobs N] [--negative-ms N] [--max-negative N]"
            " [--max-queue-bytes BYTES] [--max-cache-bytes BYTES]"
            " [--workers N] [--flush-only] [--live-cache]"
            " [--exact-pack-ranges|--no-exact-pack-ranges] [--idle-seconds N]"
            " [--auto-deferred-keys|--deferred-keys CONFIG]"
            " [--session-lease-ms N] [--session-close-ms N] [--daemonize]"
            " [--cpu-seconds N] [--address-space BYTES]"
            " [--file-size BYTES] [--open-files N]\n"
            "  %s --submit --socket PATH --tbset FILE [--priority N] X86_SOURCE\n"
            "  %s --flush-source --socket PATH X86_SOURCE\n"
            "  %s --flush-all --socket PATH\n"
            "  %s --precompile --socket PATH --x86-rootfs DIR"
            " [--latc PATH] [--jobs N] [--translation-config FILE] GUEST_ELF\n"
            "  %s --precompile-manifest --socket PATH --x86-rootfs DIR"
            " [--latc PATH] [--jobs N] --translation-config FILE MANIFEST\n"
            "  %s --register-pe-source --cache-dir DIR [--max-input BYTES] PE_FILE\n"
            "  %s --build-id\n",
            name, name, name, name, name, name, name, name, name);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--build-id")) {
        puts(LATC_BUILD_ID);
        return 0;
    }
    int once = 0, serve = 0, submit = 0, flush_source = 0, flush_all = 0;
    int precompile = 0, precompile_manifest = 0, register_pe = 0, daemonize = 0;
    enum { EXACT_PACK_AUTO, EXACT_PACK_RANGES, EXACT_PACK_CFG } exact_pack = EXACT_PACK_AUTO;
    uint32_t precompile_jobs = 0;
    const char *source = NULL;
    const char *tbset = NULL;
    const char *precompile_config = NULL;
    uint32_t priority = LATCD_PRIORITY_LIBRARY;
    LatcdConfig config = {
        .max_input = LATCD_DEFAULT_MAX_INPUT,
        .address_space_limit = LATCD_DEFAULT_ADDRESS_SPACE,
        .file_size_limit = LATCD_DEFAULT_FILE_SIZE,
        .max_queue_bytes = LATCD_DEFAULT_MAX_QUEUE_BYTES,
        .max_cache_bytes = LATCD_DEFAULT_MAX_CACHE_BYTES,
        .max_jobs = LATCD_DEFAULT_MAX_JOBS,
        .workers = 0,
        .max_negative = LATCD_DEFAULT_MAX_NEGATIVE,
        .negative_ms = LATCD_DEFAULT_NEGATIVE_MS,
        .cpu_seconds = LATCD_DEFAULT_CPU_SECONDS,
        .open_files = LATCD_DEFAULT_OPEN_FILES,
        .compress_native = true,
        .session_lease_ms = LATCD_DEFAULT_SESSION_LEASE_MS,
        .session_close_ms = LATCD_DEFAULT_SESSION_CLOSE_MS,
    };
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--once")) once = 1;
        else if (!strcmp(argv[i], "--daemonize")) daemonize = 1;
        else if (!strcmp(argv[i], "--serve")) serve = 1;
        else if (!strcmp(argv[i], "--submit")) submit = 1;
        else if (!strcmp(argv[i], "--flush-source")) flush_source = 1;
        else if (!strcmp(argv[i], "--flush-all")) flush_all = 1;
        else if (!strcmp(argv[i], "--precompile")) precompile = 1;
        else if (!strcmp(argv[i], "--register-pe-source")) register_pe = 1;
        else if (!strcmp(argv[i], "--precompile-manifest")) precompile_manifest = 1;
        else if (!strcmp(argv[i], "--flush-only")) config.flush_only = true;
        else if (!strcmp(argv[i], "--deferred-keys") && i + 1 < argc)
            config.deferred_config = argv[++i];
        else if (!strcmp(argv[i], "--auto-deferred-keys")) config.deferred_auto = true;
        else if (!strcmp(argv[i], "--live-cache")) config.live_cache = true;
        else if (!strcmp(argv[i], "--exact-pack-ranges")) exact_pack = EXACT_PACK_RANGES;
        else if (!strcmp(argv[i], "--no-exact-pack-ranges")) exact_pack = EXACT_PACK_CFG;
        else if (!strcmp(argv[i], "--idle-seconds") && i + 1 < argc) {
            char *end = NULL;
            uint64_t seconds = g_ascii_strtoull(argv[++i], &end, 10);
            if (!end || *end || seconds > UINT32_MAX) return 2;
            config.idle_seconds = seconds;
        }
        else if (!strcmp(argv[i], "--session-lease-ms") && i + 1 < argc) {
            char *end = NULL;
            uint64_t milliseconds = g_ascii_strtoull(argv[++i], &end, 10);
            if (!end || *end || !milliseconds || milliseconds > UINT32_MAX)
                return 2;
            config.session_lease_ms = milliseconds;
        }
        else if (!strcmp(argv[i], "--session-close-ms") && i + 1 < argc) {
            char *end = NULL;
            uint64_t milliseconds = g_ascii_strtoull(argv[++i], &end, 10);
            if (!end || *end || milliseconds > UINT32_MAX) return 2;
            config.session_close_ms = milliseconds;
        }
        else if (!strcmp(argv[i], "--socket") && i + 1 < argc)
            config.socket_path = argv[++i];
        else if (!strcmp(argv[i], "--cache-dir") && i + 1 < argc)
            config.cache_dir = argv[++i];
        else if (!strcmp(argv[i], "--latc") && i + 1 < argc)
            config.compiler = argv[++i];
        else if (!strcmp(argv[i], "--runner") && i + 1 < argc)
            config.runner = argv[++i];
        else if (!strcmp(argv[i], "--runtime-dir") && i + 1 < argc)
            config.runtime_dir = argv[++i];
        else if (!strcmp(argv[i], "--x86-rootfs") && i + 1 < argc)
            config.x86_rootfs = argv[++i];
        else if (!strcmp(argv[i], "--stats") && i + 1 < argc)
            config.stats_path = argv[++i];
        else if (!strcmp(argv[i], "--max-input") && i + 1 < argc)
            config.max_input = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--max-jobs") && i + 1 < argc) {
            config.max_jobs = g_ascii_strtoull(argv[++i], NULL, 10);
            config.max_jobs_explicit = true;
        } else if (!strcmp(argv[i], "--max-queue-bytes") && i + 1 < argc)
            config.max_queue_bytes = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--max-cache-bytes") && i + 1 < argc)
            config.max_cache_bytes = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--workers") && i + 1 < argc)
            config.workers = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--max-negative") && i + 1 < argc)
            config.max_negative = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--negative-ms") && i + 1 < argc)
            config.negative_ms = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--cpu-seconds") && i + 1 < argc)
            config.cpu_seconds = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--address-space") && i + 1 < argc)
            config.address_space_limit = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--file-size") && i + 1 < argc)
            config.file_size_limit = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--open-files") && i + 1 < argc)
            config.open_files = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--priority") && i + 1 < argc)
            priority = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--jobs") && i + 1 < argc)
            precompile_jobs = g_ascii_strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--tbset") && i + 1 < argc)
            tbset = argv[++i];
        else if (!strcmp(argv[i], "--translation-config") && i + 1 < argc && !precompile_config)
            precompile_config = argv[++i];
        else if ((submit || flush_source || precompile || precompile_manifest || register_pe) && !source)
            source = argv[i];
        else { usage(argv[0]); return 2; }
    }
    if (once + serve + submit + flush_source + flush_all + precompile +
            precompile_manifest + register_pe != 1 || (!register_pe && !config.socket_path) ||
        (precompile_config && !precompile && !precompile_manifest) ||
        (precompile_manifest && !precompile_config)) {
        usage(argv[0]);
        return 2;
    }
    if (register_pe) {
        if (!source || !config.cache_dir || !config.max_input || tbset || daemonize) {
            usage(argv[0]);
            return 2;
        }
        return register_pe_source(&config, source);
    }
    if (submit) {
        if (!source || !tbset) { usage(argv[0]); return 2; }
        return run_client_request(config.socket_path, LATCD_OP_SUBMIT_KEYS,
                                  source, tbset, priority);
    }
    if (flush_source) {
        if (!source || tbset) { usage(argv[0]); return 2; }
        return run_client_request(config.socket_path, LATCD_OP_FLUSH_SOURCE,
                                  source, NULL, priority);
    }
    if (flush_all) {
        if (source || tbset) { usage(argv[0]); return 2; }
        return run_client_request(config.socket_path, LATCD_OP_FLUSH_ALL,
                                  NULL, NULL, priority);
    }
    if (precompile || precompile_manifest) {
        if (!source || !config.x86_rootfs || tbset ||
            precompile_jobs > LATCD_MAX_WORKERS) {
            usage(argv[0]);
            return 2;
        }
        char *compiler = NULL;
        if (config.compiler) {
            compiler = g_canonicalize_filename(config.compiler, NULL);
        } else {
            char *executable = g_file_read_link("/proc/self/exe", NULL);
            if (!executable) {
                fprintf(stderr, "latcd: cannot resolve /proc/self/exe\n");
                return 1;
            }
            char *directory = g_path_get_dirname(executable);
            compiler = g_build_filename(directory, "latc", NULL);
            g_free(directory);
            g_free(executable);
        }
        if (!precompile_jobs) precompile_jobs = default_worker_count();
        int result;
        if (precompile_config) {
            int fd = open_effective_precompile_config(precompile_config);
            if (fd < 0) {
                result = 1;
            } else if (precompile_manifest) {
                result = latcd_run_precompile_manifest(config.socket_path,
                    config.x86_rootfs, compiler, source, precompile_jobs, fd);
            } else {
                result = latcd_run_precompile_configured(config.socket_path,
                    config.x86_rootfs, compiler, source, precompile_jobs, fd, NULL, NULL);
            }
            if (fd >= 0) close(fd);
        } else {
            result = latcd_run_precompile(config.socket_path,
                                          config.x86_rootfs, compiler,
                                          source, precompile_jobs);
        }
        g_free(compiler);
        return result;
    }
    if (!config.workers) {
        config.workers = default_worker_count();
    }
    if (config.flush_only) {
        config.offline_lookahead = latcd_offline_lookahead();
    }
    if (!config.cache_dir || !config.compiler || !config.runner ||
        !config.runtime_dir || !config.max_input || !config.max_jobs ||
        !config.max_queue_bytes || !config.max_cache_bytes ||
        !config.workers || config.workers > LATCD_MAX_WORKERS ||
        !config.max_negative || !config.negative_ms || !config.cpu_seconds ||
        !config.address_space_limit || !config.file_size_limit ||
        !config.open_files || !config.session_lease_ms) {
        usage(argv[0]);
        return 2;
    }
    char error[512] = {0};
    if (daemonize && !serve) {
        fprintf(stderr, "latcd: --daemonize requires --serve\n");
        return 2;
    }
    if (config.live_cache && (!serve || !single_generation_enabled())) {
        fprintf(stderr, "latcd: --live-cache requires --serve with single-generation caches\n");
        return 2;
    }
    bool ranges_supported = serve && config.flush_only && !single_generation_enabled() &&
        !g_strcmp0(getenv("LATC_TBSET_SELECTION"), "exact");
    if (exact_pack == EXACT_PACK_RANGES && !ranges_supported) {
        fprintf(stderr, "latcd: --exact-pack-ranges requires --serve --flush-only, "
                "LATCD_SINGLE_GENERATION=0 and LATC_TBSET_SELECTION=exact\n");
        return 2;
    }
    bool auto_exact_pack_ranges = exact_pack == EXACT_PACK_AUTO && ranges_supported;
    config.exact_pack_ranges = exact_pack == EXACT_PACK_RANGES || auto_exact_pack_ranges;
    if (((config.deferred_auto || config.deferred_config) && !config.exact_pack_ranges) ||
        (config.deferred_auto && config.deferred_config)) {
        fprintf(stderr, "latcd: select one deferred key option with exact multi-generation flush-only mode\n");
        return 2;
    }
    if (validate_toolchain(&config, error, sizeof(error))) {
        fprintf(stderr, "latcd: %s\n", error);
        return 1;
    }
    struct rlimit inherited_cpu;
    if (getrlimit(RLIMIT_CPU, &inherited_cpu) == 0 &&
        inherited_cpu.rlim_max != RLIM_INFINITY &&
        config.cpu_seconds > inherited_cpu.rlim_max) {
        fprintf(stderr,
                "latcd: CPU limit %u exceeds inherited hard limit %llu; using %llu seconds\n",
                config.cpu_seconds,
                (unsigned long long)inherited_cpu.rlim_max,
                (unsigned long long)inherited_cpu.rlim_max);
    }
    if (daemonize) {
        pid_t child = fork();
        if (child < 0) return 1;
        if (child > 0) return 0;
        if (setsid() < 0) _exit(1);
        child = fork();
        if (child < 0) _exit(1);
        if (child > 0) _exit(0);
        if (chdir("/")) _exit(1);
        long maximum = sysconf(_SC_OPEN_MAX);
        for (int fd = 3; fd < maximum; fd++) close(fd);
    }
    if (once && single_generation_enabled()) {
        fprintf(stderr, "latcd: --once has no effective runner configuration; use --serve or LATCD_SINGLE_GENERATION=0\n");
        return 1;
    }
    int cache_owner = acquire_cache_owner(&config, auto_exact_pack_ranges, error, sizeof(error));
    if (cache_owner < 0) {
        fprintf(stderr, "latcd: %s\n", error);
        return 1;
    }
    config.cache_owner = cache_owner;
    if (config.deferred_config && prepare_deferred_config(&config, error, sizeof(error))) {
        fprintf(stderr, "latcd: %s\n", error);
        close(cache_owner);
        return 1;
    }
    sweep_compiler_scratch();
    int result = serve ? run_service(&config) : run_once(&config);
    close(cache_owner);
    return result;
}
