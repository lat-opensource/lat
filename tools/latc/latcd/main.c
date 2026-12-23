#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "latcd-protocol.h"
#include "lat-aot-v2.h"
#include "lat-translation-config.h"
#include "lat-tb-key-set.h"
#include "latc-build-id.h"
#include "module-inspect.h"
#include "native-image.h"
#include "journal-store.h"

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
static long superseded_grace_seconds(void);
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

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
#define LATCD_DEFAULT_OPEN_FILES 256u
#define LATCD_BATCH_QUIET_US (INT64_C(100) * 1000)
#define LATCD_BATCH_MAX_US (INT64_C(500) * 1000)
#define LATCD_EXCLUSIVE_DEFAULT_BYTES UINT64_MAX
#define LATCD_EXCLUSIVE_WORK_RATIO 4u
#define LATCD_DOMINANT_WORK_RATIO 4u
#define LATCD_COMPETING_THREADS 1u
#define LATCD_COMPETING_NICE 10
#define LATCD_SUPERSEDED_DIRNAME ".superseded"
#define LATCD_CACHE_MULTI_EXACT_RANGES 'R'
#define LATCD_MULTI_CURRENT_RAW 8u
#define LATCD_MAX_CHANNELS 128u
#define LATCD_MAX_FLUSHES 128u
#define LATCD_DEFAULT_SESSION_LEASE_MS 15000u
#define LATCD_DEFAULT_SESSION_CLOSE_MS 1000u
#define LATCD_MAX_SESSIONS 4096u
#define LATCD_MAX_SESSION_PARTICIPANTS 4096u
#define LATCD_MAX_DEFERRED_SOURCES 4096u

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
    bool max_jobs_explicit;
    uint32_t workers;
    uint32_t max_negative;
    uint32_t negative_ms;
    uint32_t cpu_seconds;
    uint32_t open_files;
    bool flush_only;
    bool exact_pack_ranges;
    uint32_t idle_seconds;
    uint32_t session_lease_ms;
    uint32_t session_close_ms;
    int cache_owner;
} LatcdConfig;

typedef struct LatcdCurrentManifest {
    unsigned version;
    char *module;
    char *native;
    char *tbset;
    char *module_sha256;
    char *native_sha256;
    char *config_sha256;
    uint64_t native_size;
    uint64_t published_sequence;
} LatcdCurrentManifest;

typedef struct LatcdNativeIdentity {
    char sha256[65];
    uint64_t size;
} LatcdNativeIdentity;

static void current_manifest_clear(LatcdCurrentManifest *manifest);
static int current_manifest_read(const LatcdConfig *config, const char *hex,
                                 LatcdCurrentManifest *manifest);
static int persisted_manifest_valid(const LatcdConfig *config,
                                    const char source_key[65],
                                    const uint8_t digest[32],
                                    const uint8_t *expected_config);
static int cached_module_inspect(const char *path, const uint8_t digest[32],
                                 const uint8_t *config_digest,
                                 LatAotModuleInfoV2 *info);
static bool manifest_config_matches(const LatcdCurrentManifest *manifest,
                                    const uint8_t digest[32]);
static void remove_superseded_generation(const LatcdConfig *config,
                                         const char *source_hex,
                                         const char *module_name,
                                         const char *native_name,
                                         const char *tbset_name);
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

static bool configured_cache_hit(const LatcdConfig *config,
                                 const uint8_t source[32],
                                 const LatcdEffectiveConfig *effective,
                                 int tbset_fd, uint64_t *published_sequence);
typedef struct LatcdJob {
    char *snapshot;
    struct stat source_identity;
    char *tbset;
    bool tbset_canonical;
    bool running;
    bool dirty;
    bool batch;
    bool exclusive;
    bool competing;
    LatcdEffectiveConfig effective;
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
    bool migration_has_report;
    char migration_mode[16];
    char migration_fallback[32];
    uint64_t migration_changed_fields;
    uint64_t migration_retained_tus;
    uint64_t migration_affected_tus;
    uint64_t migration_retained_keys;
    uint64_t migration_compile_keys;
} LatcdJob;

typedef struct LatcdSourceState {
    uint64_t accepted_sequence;
    uint64_t runtime_accepted_sequence;
    uint64_t published_sequence;
    uint64_t failed_sequence;
} LatcdSourceState;

typedef struct LatcdSessionParticipant {
    int64_t last_seen_us;
} LatcdSessionParticipant;

typedef struct LatcdSession {
    GHashTable *participants;
    GHashTable *sources;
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

typedef struct LatcdService {
    const LatcdConfig *config;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    GPtrArray *queue;
    GHashTable *active;
    GHashTable *running_sources;
    GHashTable *negative;
    GHashTable *source_states;
    GHashTable *journal_receipts;
    GHashTable *sessions;
    GHashTable *deferred;
    pthread_t *workers;
    int stopping;
    uint64_t next_sequence;
    uint64_t requests;
    uint64_t queued;
    uint64_t deduplicated;
    uint64_t source_snapshots;
    uint64_t source_reuses;
    uint64_t config_migrations;
    uint64_t config_migration_reuse;
    uint64_t config_migration_partial;
    uint64_t config_migration_full;
    uint64_t config_migration_retained_keys;
    uint64_t config_migration_compile_keys;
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

static void digest_hex(const uint8_t digest[32], char hex[65])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        hex[i * 2] = digits[digest[i] >> 4];
        hex[i * 2 + 1] = digits[digest[i] & 15];
    }
    hex[64] = '\0';
}

static bool digest_from_hex(const char *text, uint8_t digest[32])
{
    if (!text || strlen(text) != 64) return false;
    for (size_t i = 0; i < 32; i++) {
        int high = g_ascii_xdigit_value(text[i * 2]);
        int low = g_ascii_xdigit_value(text[i * 2 + 1]);
        if (high < 0 || low < 0) return false;
        digest[i] = (uint8_t)((high << 4) | low);
    }
    return true;
}

static bool digest_text_valid(const char *text)
{
    if (!text || strlen(text) != 64) return false;
    for (size_t i = 0; i < 64; i++) {
        if (!g_ascii_isxdigit(text[i])) return false;
    }
    return true;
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
        (existing[0] == LATCD_CACHE_MULTI ||
         existing[0] == LATCD_CACHE_MULTI_EXACT_RANGES ||
         existing[0] == LATCD_CACHE_DEFERRED);
    /* Keep old multi-generation caches on their original packing policy. */
    if (auto_exact_pack_ranges && (known ? existing[0] == LATCD_CACHE_MULTI : n > 0)) {
        config->exact_pack_ranges = false;
    }
    bool deferred = config->deferred_auto || config->deferred_config;
    char policy = deferred ? LATCD_CACHE_DEFERRED :
                  config->exact_pack_ranges ? LATCD_CACHE_MULTI_EXACT_RANGES :
                  LATCD_CACHE_MULTI;
    bool incompatible = known &&
        (((existing[0] == LATCD_CACHE_MULTI) != (policy == LATCD_CACHE_MULTI)) ||
         (((existing[0] == LATCD_CACHE_MULTI_EXACT_RANGES ||
            existing[0] == LATCD_CACHE_DEFERRED)) != config->exact_pack_ranges) ||
         ((existing[0] == LATCD_CACHE_DEFERRED) != deferred));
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
                break;
            }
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
    if (known) policy = existing[0];
    char *owner = g_strdup_printf("%c\npid=%ld\nsocket=%s\nbuild_id=%s\n",
                                  policy, (long)getpid(), config->socket_path, LATC_BUILD_ID);
    size_t length = strlen(owner);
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

static uint32_t source_key_flags(void)
{
    return LAT_AOT_TB_PARALLEL | LAT_AOT_TB_CODE64;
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
                           uint8_t digest[32], struct stat *identity,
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
    if (validate_x86_elf(source_fd, before.st_size, error, error_size)) {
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
    if (validate_x86_elf(source_fd, before.st_size, error, error_size)) {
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

static bool publish_file_identity(const LatcdConfig *config, bool native_module,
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
    g_autofree char *name = file_identity_name(status);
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
    g_free(directory);
    return published;
}

static int journal_build_id(uint8_t build[32]);

static ssize_t read_config_file(const char *path, void *bytes, size_t capacity)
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

static int snapshot_tbset(int tbset_fd, const char *source_path,
                          const char *temporary_dir,
                          const uint8_t source_digest[32],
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
    Elf64_Ehdr header = {0};
    g_autofree Elf64_Phdr *phdrs = NULL;
    uint64_t load_base = UINT64_MAX;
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

    LatTbKeySet set;
    if (lat_tb_key_set_read_fd_mode(tbset_fd, source_digest, source_key_flags(),
                                     &set, error, error_size)) {
        return -1;
    }
    for (size_t record = 0; record < set.count; record++) {
        uint64_t rva = set.keys[record].guest_rva;
        bool executable = false;
        for (uint16_t i = 0; i < header.e_phnum; i++) {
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
        source_key_flags(), error, error_size) ||
                 fsync(output_fd);
    if (close(output_fd)) result = -1;
    output_fd = -1;
    lat_tb_key_set_destroy(&set);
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

static int merge_tbset(const LatcdConfig *config, const uint8_t digest[32],
                       const char *incoming, char **canonical, bool *changed,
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
    char *name = g_strdup_printf("%s.tbset", source_hex);
    char *final = g_build_filename(directory, name, NULL);
    g_free(name);
    LatTbKeySet incoming_set = {0};
    LatTbKeySet existing = {0};
    LatTbKeySet merged = {0};
    pthread_mutex_lock(&cache_lock);
    uint32_t key_flags = source_key_flags();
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

static int prepare_compile_delta(const LatcdConfig *config,
                                 const uint8_t digest[32],
                                 const char *known_path,
                                 const LatcdEffectiveConfig *effective,
                                 char **delta_path, bool *has_base, bool *empty,
                                 bool *config_mismatch,
                                 char *error, size_t error_size)
{
    LatTbKeySet known = {0};
    LatTbKeySet delta = {0};
    *delta_path = NULL;
    *has_base = false;
    *empty = false;
    *config_mismatch = false;
    uint32_t key_flags = source_key_flags();
    int result = lat_tb_key_set_read_file_mode(known_path, digest, NULL,
                                               key_flags, &known, error, error_size);
    if (!result) {
        char source_hex[65];
        digest_hex(digest, source_hex);
        LatcdCurrentManifest manifest = {0};
        char *module_path = NULL;
        char *native_path = NULL;
        LatAotModuleInfoV2 info;
        pthread_mutex_lock(&cache_lock);
        bool present = !current_manifest_read(config, source_hex, &manifest) &&
                       *manifest.tbset &&
                       digest_text_valid(manifest.module_sha256) &&
                       digest_text_valid(manifest.native_sha256);
        bool same_config = present &&
            manifest_config_matches(&manifest, effective->digest);
        uint8_t inspect_config[32] = {0};
        bool current_valid = present &&
            (same_config ||
             (manifest.config_sha256 &&
              digest_from_hex(manifest.config_sha256, inspect_config)));
        if (same_config) {
            memcpy(inspect_config, effective->digest, sizeof(inspect_config));
        }
        if (current_valid) {
            module_path = g_build_filename(config->cache_dir,
                                           manifest.module, NULL);
            native_path = g_build_filename(config->cache_dir,
                                           manifest.native, NULL);
            current_valid = cached_module_inspect(module_path, digest,
                                                  inspect_config, &info) &&
                            !access(native_path, R_OK);
        }
        if (current_valid) {
            *has_base = true;
            if (!same_config) {
                *config_mismatch = true;
            } else {
                result = lat_aot_v2_module_missing_tbset_file(
                    module_path, known_path, &info, &delta,
                    error, error_size);
            }
        }
        pthread_mutex_unlock(&cache_lock);
        g_free(native_path);
        g_free(module_path);
        current_manifest_clear(&manifest);
    }
    if (!result && *has_base && !*config_mismatch && !delta.count) {
        *empty = true;
    } else if (!result && *has_base && !*config_mismatch) {
        char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
        char *path = g_build_filename(temporary_dir, "delta-XXXXXX", NULL);
        g_free(temporary_dir);
        int fd = g_mkstemp_full(path, O_RDWR | O_CLOEXEC, 0600);
        delta.sequence = known.sequence;
        if (fd < 0 || lat_tb_key_set_write_fd_mode(fd, &delta, key_flags,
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

static uint64_t tbset_record_count(const char *path,
                                   const uint8_t digest[32])
{
    if (!path) return UINT64_MAX;
    LatTbKeySet keys = {0};
    char error[128] = {0};
    int result = lat_tb_key_set_read_file_mode(path, digest, NULL,
        source_key_flags(), &keys, error, sizeof(error));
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

static void load_migration_report(const char *path, LatcdJob *job)
{
    if (!path || !job) return;
    g_autofree char *contents = NULL;
    gsize length = 0;
    if (!g_file_get_contents(path, &contents, &length, NULL)) return;
    g_auto(GStrv) lines = g_strsplit(contents, "\n", -1);
    for (char **line = lines; line && *line; line++) {
        const char *text = *line;
        if (g_str_has_prefix(text, "mode=")) {
            g_strlcpy(job->migration_mode, text + strlen("mode="),
                      sizeof(job->migration_mode));
        } else if (g_str_has_prefix(text, "fallback=")) {
            g_strlcpy(job->migration_fallback, text + strlen("fallback="),
                      sizeof(job->migration_fallback));
        } else if (g_str_has_prefix(text, "changed_fields=")) {
            const char *value = text + strlen("changed_fields=");
            if (g_str_has_prefix(value, "0x")) value += 2;
            job->migration_changed_fields = g_ascii_strtoull(value, NULL, 16);
        } else if (g_str_has_prefix(text, "retained_tus=")) {
            job->migration_retained_tus = g_ascii_strtoull(
                text + strlen("retained_tus="), NULL, 10);
        } else if (g_str_has_prefix(text, "affected_tus=")) {
            job->migration_affected_tus = g_ascii_strtoull(
                text + strlen("affected_tus="), NULL, 10);
        } else if (g_str_has_prefix(text, "retained_keys=")) {
            job->migration_retained_keys = g_ascii_strtoull(
                text + strlen("retained_keys="), NULL, 10);
        } else if (g_str_has_prefix(text, "compile_keys=")) {
            job->migration_compile_keys = g_ascii_strtoull(
                text + strlen("compile_keys="), NULL, 10);
        }
    }
    job->migration_has_report = job->migration_mode[0] != '\0';
}

static int run_compiler(const LatcdConfig *config, uint32_t worker_index,
                        uint32_t compiler_threads, bool competing,
                        const char *source, const char *tbset,
                        const char *config_path,
                        const char *base_native, const char *base_module,
                        const char *observed_tbset, const char *output_native,
                        const char *output, const uint8_t digest[32],
                        LatcdJob *migration_job, bool migrate_config,
                        char *error, size_t error_size)
{
    if (validate_toolchain(config, error, error_size)) {
        return -1;
    }
    const char *arguments[] = {
        config->compiler, "compile-module", source,
        "-o", output, "--runner", config->runner,
        "--runtime-dir", config->runtime_dir, NULL, NULL, NULL, NULL,
    };
    if (tbset) {
        arguments[9] = "--tbset";
        arguments[10] = tbset;
    }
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
    char *migration_report = migration_job && migrate_config ?
        g_build_filename(scratch, "migration.report", NULL) : NULL;
    char *migration_report_environment = migration_report ?
        g_strdup_printf("LATC_MIGRATION_REPORT=%s", migration_report) : NULL;
    char *guest_prefix = config->x86_rootfs ?
        g_strdup_printf("LAT_LD_PREFIX=%s", config->x86_rootfs) : NULL;
    const char *compile_timing = getenv("LATCD_COMPILE_TIMING") ?
        "LATC_COMPILE_TIMING=1" : NULL;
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
    /* Migration needs the complete key set regardless of the layout policy. */
    g_autofree char *migration_tbset_environment = migrate_config && observed_tbset ?
        g_strdup_printf("LATC_MIGRATION_TBSET=%s", observed_tbset) : NULL;
    g_autofree char *observed_tbset_environment =
        config->exact_pack_ranges &&
        base_native && base_module && observed_tbset ?
        g_strdup_printf("LATC_PACK_OBSERVED_TBSET=%s", observed_tbset) : NULL;
    const char *script_dir = getenv("LATC_SCRIPT_DIR");
    g_autofree char *script_dir_environment = script_dir && *script_dir ?
        g_strdup_printf("LATC_SCRIPT_DIR=%s", script_dir) : NULL;
    const char *disable_local_dispatch =
        getenv("LATC_DISABLE_LOCAL_DISPATCH");
    g_autofree char *effective_environment = config_path ?
        g_strdup_printf("LATC_AOT_V2_CONFIG_VERIFY=%s", config_path) : NULL;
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
    if (allow_zero_eflags_stub) {
        environment[environment_count++] = allow_zero_eflags_stub;
    }
    if (observed_tbset_environment) {
        environment[environment_count++] = observed_tbset_environment;
    }
    if (script_dir_environment) {
        environment[environment_count++] = script_dir_environment;
    }
    if (disable_local_dispatch && *disable_local_dispatch) {
        environment[environment_count++] = "LATC_DISABLE_LOCAL_DISPATCH=1";
    }
    if (effective_environment) environment[environment_count++] = effective_environment;
    if (migrate_config) {
        environment[environment_count++] = "LATC_NATIVE_MIGRATE_CONFIG=1";
    }
    if (migration_tbset_environment) {
        environment[environment_count++] = migration_tbset_environment;
    }
    if (migration_report_environment) {
        environment[environment_count++] = migration_report_environment;
    }
    environment[environment_count++] = "LATC_SKIP_FINAL_INSPECT=1";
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
        execve(config->compiler, (char *const *)arguments,
               (char *const *)environment);
        _exit(127);
    }
    close(lease);
    if (child < 0) {
        (void)reap_compiler_scratch(scratch, 0);
        g_free(library_path);
        g_free(temporary_path);
        g_free(migration_report);
        g_free(migration_report_environment);
        g_free(guest_prefix);
        g_free(aot_threads);
        g_free(native_base);
        g_free(module_base);
        g_free(native_output);
        g_free(trusted_digest);
        return fail(error, error_size, "cannot start compiler: %s",
                    strerror(fork_error));
    }
    setpgid(child, child);
    compiler_process_groups[worker_index] = child;
    if (stop_requested) {
        kill(-child, SIGTERM);
    }
    int status = 0;
    pid_t waited;
    struct rusage usage = {0};
    do {
        waited = wait4(child, &status, 0, &usage);
    } while (waited < 0 && errno == EINTR);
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
    if (migration_report) load_migration_report(migration_report, migration_job);
    if (!reap_compiler_scratch(scratch, child)) {
        fprintf(stderr, "latcd: deferred compiler scratch cleanup: %s\n", scratch);
    }
    g_free(library_path);
    g_free(temporary_path);
    g_free(migration_report);
    g_free(migration_report_environment);
    g_free(guest_prefix);
    g_free(aot_threads);
    g_free(native_base);
    g_free(module_base);
    g_free(native_output);
    g_free(trusted_digest);
    if (waited < 0) {
        return fail(error, error_size, "cannot wait for compiler: %s",
                    strerror(wait_error));
    }
    if (compile_timing) {
        bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
        const char *mode = base_native || base_module ? "incremental" : "initial";
        fprintf(stderr,
                "latcd: timing compiler source=%s mode=%s status=%s "
                "wall_ms=%" PRIi64 " maxrss_kib=%ld keys=%" PRIi64
                " threads=%u"
                " user_ms=%" PRIi64 " sys_ms=%" PRIi64
                " inblock=%ld oublock=%ld\n",
                digest_text, mode, ok ? "ok" : "failed",
                (g_get_monotonic_time() - compiler_started) / 1000,
                usage.ru_maxrss, tbset_keys, aot_thread_count,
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

#include "native-storage.inc.c"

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

static bool module_config_matches(const LatAotModuleInfoV2 *info,
                                  const uint8_t digest[32])
{
    return info->has_translation_config &&
           !memcmp(info->translation_config_sha256, digest, 32);
}

static bool manifest_config_matches(const LatcdCurrentManifest *manifest,
                                    const uint8_t digest[32])
{
    char hex[65];
    digest_hex(digest, hex);
    return manifest->config_sha256 &&
           !strcmp(manifest->config_sha256, hex);
}

static int cached_module_inspect(const char *path, const uint8_t digest[32],
                                 const uint8_t *config_digest,
                                 LatAotModuleInfoV2 *info)
{
    uint8_t codegen_id[32];
    expected_codegen_id(codegen_id);
    return owned_module_inspect(path, info) &&
           !memcmp(info->note.source_sha256, digest, 32) &&
           !memcmp(info->note.codegen_id, codegen_id, 32) &&
           (!config_digest || module_config_matches(info, config_digest));
}

typedef struct LatcdCacheEntry {
    char *module_path;
    char *native_path;
    char *tbset_path;
    char *index_path;
    char *module_name;
    uint64_t size;
    struct timespec modified;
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

static bool cache_current_generation_name(const LatcdConfig *config,
                                          const char *name)
{
    if (!cache_generated_name(name)) {
        return false;
    }
    char source_hex[65];
    memcpy(source_hex, name, 64);
    source_hex[64] = '\0';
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

static int cache_make_room_impl(const LatcdConfig *config, uint64_t incoming,
                           const char *incoming_name, bool evict,
                           char *error, size_t error_size)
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
    GPtrArray *entries = g_ptr_array_new_with_free_func(cache_entry_free);
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        char digest_text[65];
        bool is_module = cache_module_name(name, digest_text);
        if (!is_module && !cache_generated_name(name)) {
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
    g_dir_close(directory);
    g_ptr_array_sort(entries, cache_entry_compare);
    uint64_t evictable = 0;
    for (guint i = 0; i < entries->len; i++) {
        LatcdCacheEntry *entry = g_ptr_array_index(entries, i);
        if (cache_index_points_to(entry->index_path, entry->module_name)) {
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
    return cache_make_room_impl(config, incoming, incoming_name, evict,
                                error, error_size);
}

static void current_manifest_clear(LatcdCurrentManifest *manifest)
{
    g_free(manifest->module);
    g_free(manifest->native);
    g_free(manifest->tbset);
    g_free(manifest->module_sha256);
    g_free(manifest->native_sha256);
    g_free(manifest->config_sha256);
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
        if (cached_module_inspect(old_path, info->note.source_sha256, NULL,
                                  &old_info) &&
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
    if (!info->has_translation_config) {
        return fail(error, error_size,
                    "published module lacks an effective configuration");
    }
    char config_hex[65];
    digest_hex(info->translation_config_sha256, config_hex);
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
        native_fd, &native_identity, error, error_size);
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
         !g_strcmp0(selected.config_sha256, latest.config_sha256) &&
         selected.native_size == latest.native_size &&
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
    (void)new_pair;
    if (same_pair &&
        ((previous.config_sha256 && strcmp(previous.config_sha256, config_hex)) ||
         (previous.module_sha256 && strcmp(previous.module_sha256, module_sha256)) ||
         (previous.native_sha256 &&
          strcmp(previous.native_sha256, native_identity.sha256)) ||
         (previous.native_size && previous.native_size != native_identity.size))) {
        current_manifest_clear(&previous);
        g_free(module_sha256);
        return fail(error, error_size, "current module/native pair content changed");
    }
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
        "\"codegen_id\":\"%s\",\"config_sha256\":\"%s\","
        "\"module_sha256\":\"%s\",\"native_sha256\":\"%s\","
        "\"native_file_sha256\":\"%s\",\"native_storage\":\"%s\","
        "\"native_size\":%" PRIu64 ",\"native_file_size\":%" PRIu64 ",",
        LATCD_MULTI_CURRENT_RAW, module_name, native_name, tbset_name, hex,
        codegen, config_hex, module_sha256, native_identity.sha256,
        native_identity.sha256, "raw", native_identity.size, native_identity.size);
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

static unsigned manifest_version(const char *contents)
{
    const char *field = strstr(contents, "\"version\":");
    if (!field) return 0;
    const char *begin = field + strlen("\"version\":");
    char *end = NULL;
    unsigned long value = strtoul(begin, &end, 10);
    if (end == begin || (*end != ',' && *end != '}') ||
        (value != 6 && value != 7 &&
         value != LATCD_MULTI_CURRENT_RAW)) {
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
    manifest->config_sha256 = manifest_string(contents, "config_sha256");
    manifest->native_size = manifest_u64(contents, "native_size");
    /* Preserve the raw manifest format and verify its redundant identity. */
    g_autofree char *storage = manifest_string(contents, "native_storage");
    g_autofree char *file_sha = manifest_string(contents, "native_file_sha256");
    uint64_t file_size = manifest_u64(contents, "native_file_size");
    const char *sequence = strstr(contents, "\"published_sequence\":");
    const char *sequence_value = sequence ? strchr(sequence, ':') + 1 : NULL;
    char *end = NULL;
    manifest->published_sequence = sequence ?
        g_ascii_strtoull(sequence_value, &end, 10) : 0;
    bool native_suffix = manifest->native &&
                         g_str_has_suffix(manifest->native, ".native");
    bool current_version = version == LATCD_MULTI_CURRENT_RAW;
    bool config_metadata = manifest->config_sha256 ?
        digest_text_valid(manifest->config_sha256) : !current_version;
    bool file_identity = manifest->native_size &&
        file_size == manifest->native_size && digest_text_valid(file_sha) &&
        !g_strcmp0(file_sha, manifest->native_sha256);
    bool native_metadata = (!storage || !strcmp(storage, "raw")) &&
        (current_version ?
         (digest_text_valid(manifest->module_sha256) && file_identity) :
         (version == 6 || file_identity));
    int result = !manifest->module || !manifest->native || !manifest->tbset ||
        strlen(manifest->module) <= 3 ||
        strcmp(manifest->module + strlen(manifest->module) - 3, ".so") ||
        !native_suffix || !config_metadata || !native_metadata ||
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
                                 const LatcdEffectiveConfig *effective,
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
                   *manifest.tbset &&
                   manifest_config_matches(&manifest, effective->digest);
    if (covered) {
        module_path = g_build_filename(config->cache_dir,
                                        manifest.module, NULL);
        native_path = g_build_filename(config->cache_dir,
                                        manifest.native, NULL);
        covered = cached_module_inspect(module_path, digest,
                                        effective->digest, &info) &&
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
    if (module && cached_module_inspect(module, digest, NULL, &info)) {
        result = lat_aot_v2_module_read_tbset_file(module, &info, &old_keys,
                                                   error, error_size);
    }
    g_free(module);
    current_manifest_clear(&previous);
    pthread_mutex_unlock(&cache_lock);
    if (result || !old_keys.count) {
        goto out;
    }
    uint32_t key_flags = source_key_flags();
    if (lat_tb_key_set_read_file_mode(requested, digest, NULL, key_flags,
                                     &incoming, error, error_size) ||
        lat_tb_key_set_union_mode(&old_keys, &incoming, key_flags, &complete,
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
        result = lat_tb_key_set_write_fd_mode(fd, &complete, key_flags,
                                               error, error_size);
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

static int write_effective_config_file(const char *temporary_dir,
                                       const LatcdEffectiveConfig *effective,
                                       char **path, char *error,
                                       size_t error_size)
{
    if (!effective || !effective->bytes) {
        return fail(error, error_size, "missing effective configuration");
    }
    gsize size;
    const void *data = g_bytes_get_data(effective->bytes, &size);
    *path = g_build_filename(temporary_dir, "config-XXXXXX", NULL);
    int fd = g_mkstemp_full(*path, O_RDWR | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && !write_fd_all(fd, data, size, error, error_size) &&
              !fchmod(fd, 0400);
    if (fd >= 0 && close(fd)) ok = false;
    if (!ok) {
        if (!error[0]) {
            fail(error, error_size, "cannot stage effective configuration: %s",
                 strerror(errno));
        }
        if (fd >= 0) unlink(*path);
        g_clear_pointer(path, g_free);
        return -1;
    }
    return 0;
}

static void mark_migration_full_fallback(LatcdJob *job, const char *tbset,
                                            const uint8_t digest[32])
{
    if (!job) return;
    job->migration_has_report = true;
    g_strlcpy(job->migration_mode, "full", sizeof(job->migration_mode));
    g_strlcpy(job->migration_fallback, "compiler_retry",
              sizeof(job->migration_fallback));
    job->migration_retained_tus = 0;
    job->migration_affected_tus = 0;
    job->migration_retained_keys = 0;
    uint64_t count = tbset_record_count(tbset, digest);
    job->migration_compile_keys = count == UINT64_MAX ? 0 : count;
}

static int publish_snapshot(const LatcdConfig *config, uint32_t worker_index,
                            const LatcdEffectiveConfig *effective,
                            const char *snapshot, const char *compile_tbset,
                            const char *complete_tbset,
                            const uint8_t digest[32],
                            uint64_t published_sequence, bool config_mismatch,
                            LatcdResponseV2 *response,
                            LatcdJob *timing_job)
{
    if (!effective || !effective->bytes) {
        return fail(response->message, sizeof(response->message),
                    "publication requires an effective configuration");
    }
    char error[sizeof(response->message)] = {0};
    char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
    char *module = NULL;
    char *native = NULL;
    char *tbset_copy = NULL;
    char *config_path = NULL;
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
    bool migrate_config = false;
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
        g_strlcpy(tbset_hex, lat_file_digest_get_hex(checksum),
                  sizeof(tbset_hex));
        lat_file_digest_free(checksum);
    }
    module_name = complete_tbset ?
        g_strdup_printf("%s-%s.so", hex, tbset_hex) :
        g_strdup_printf("%s.so", hex);
    native_name = complete_tbset ?
        g_strdup_printf("%s-%s.native", hex, tbset_hex) :
        g_strdup_printf("%s.native", hex);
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
    if (!current_manifest_read(config, hex, &current)) {
        char *current_module = g_build_filename(config->cache_dir,
                                                 current.module, NULL);
        char *current_native = g_build_filename(config->cache_dir,
                                                 current.native, NULL);
        char *current_tbset = *current.tbset ?
            g_build_filename(config->cache_dir, current.tbset, NULL) : NULL;
        bool current_hit = manifest_config_matches(&current, effective->digest) &&
            cached_module_inspect(current_module, digest,
                                  effective->digest, &info) &&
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
    bool cache_hit =
        cached_module_inspect(final_module, digest, effective->digest, &info) &&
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
    if (complete_tbset && compile_tbset &&
        (config_mismatch || strcmp(compile_tbset, complete_tbset))) {
        LatcdCurrentManifest previous = {0};
        if (!current_manifest_read(config, hex, &previous)) {
            bool same_config = manifest_config_matches(&previous,
                                                       effective->digest);
            bool manifest_valid = persisted_manifest_valid(
                config, hex, digest,
                same_config ? effective->digest : NULL);
            if (manifest_valid) {
                int snap = snapshot_current_pair(
                    config, &previous, digest, temporary_dir,
                    &base_native, &base_module, error, sizeof(error));
                if (!snap && !base_native) {
                    char *cached_base = g_build_filename(config->cache_dir,
                                                          previous.native, NULL);
                    int result = snapshot_cached_file(cached_base, temporary_dir,
                        config->file_size_limit, &base_native,
                        error, sizeof(error));
                    g_free(cached_base);
                    snap = result;
                }
                if (snap) {
                    if (config_mismatch) {
                        fprintf(stderr,
                                "latcd: cross-config migration base unavailable: %s\n",
                                error[0] ? error : "unknown error");
                        error[0] = '\0';
                        g_clear_pointer(&base_native, g_free);
                        g_clear_pointer(&base_module, g_free);
                    } else {
                        current_manifest_clear(&previous);
                        pthread_mutex_unlock(&cache_lock);
                        goto out;
                    }
                }
            }
        }
        current_manifest_clear(&previous);
    }
    migrate_config = config_mismatch && base_native != NULL;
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

    if (write_effective_config_file(temporary_dir, effective, &config_path,
                                    error, sizeof(error))) {
        goto out;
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
                                       compiler_threads, competing, snapshot,
                                       compile_tbset, config_path,
                                       base_native, base_module, complete_tbset, native,
                                       module, digest, timing_job, migrate_config,
                                       error, sizeof(error));
    int inspect_result;
    if (compiler_result) {
        if (!base_native) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto out;
        }
        fprintf(stderr,
                "latcd: incremental compile failed, retrying full compile: %s\n",
                error[0] ? error : "unknown error");
        inspect_result = -1;
    } else {
        inspect_result = complete_tbset ?
            lat_aot_v2_module_inspect_and_validate_tbset_file(
                module, complete_tbset, &info, error, sizeof(error)) :
            lat_aot_v2_module_inspect_file(module, &info, error, sizeof(error));
    }
    /* A failed merge or incomplete coverage gets one clean retry using
     * every requested key and any keys retained from the active generation. */
    if (inspect_result && base_native && complete_tbset) {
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
                                       compiler_threads, competing, snapshot,
                                       full_compile_tbset, config_path,
                                       NULL, NULL, NULL, native, module, digest,
                                       timing_job, false, error, sizeof(error));
        if (compiler_result) {
            status = LATCD_STATUS_COMPILE_FAILED;
            goto out;
        }
        if (migrate_config) {
            mark_migration_full_fallback(timing_job, full_compile_tbset, digest);
        }
        unlink(base_native);
        g_clear_pointer(&base_native, g_free);
        if (base_module) unlink(base_module);
        g_clear_pointer(&base_module, g_free);
        inspect_result = lat_aot_v2_module_inspect_and_validate_tbset_file(
            module, complete_tbset, &info, error, sizeof(error));
    }
    uint8_t codegen_id[32];
    expected_codegen_id(codegen_id);
    if (inspect_result || memcmp(info.note.source_sha256, digest, 32) ||
        memcmp(info.note.codegen_id, codegen_id, 32)) {
        if (!error[0]) {
            snprintf(error, sizeof(error),
                     "compiled module source or codegen identity mismatch");
        }
        status = LATCD_STATUS_INVALID_MODULE;
        goto out;
    }
    if (!module_config_matches(&info, effective->digest)) {
        fail(error, sizeof(error),
             "compiled module effective configuration mismatch");
        status = LATCD_STATUS_INVALID_MODULE;
        goto out;
    }
    LatNativeImageHeaderV2 native_header;
    if (lat_native_image_inspect_file(native, &native_header,
                                      error, sizeof(error)) ||
        !(native_header.flags & LAT_NATIVE_IMAGE_CONFIG_VERIFIED) ||
        memcmp(native_header.translation_config_sha256,
               effective->digest, sizeof(effective->digest)) ||
        memcmp(native_header.guest_sha256, digest, 32) ||
        strcmp(native_header.lat_build_id, LATC_BUILD_ID)) {
        if (!error[0]) {
            fail(error, sizeof(error),
                 "compiled native effective configuration mismatch");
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
    native_name = g_strdup_printf("%s-%s.native", hex, generation);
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
                        (uint64_t)native_status.st_size + tbset_size;
    if (cache_make_room(config, incoming, module_name, false,
                        error, sizeof(error))) {
        pthread_mutex_unlock(&cache_lock);
        goto out;
    }
    if (!link(module, final_module)) {
        module_staged = true;
    }
    if (module_staged && !link(native, final_native)) {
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
    if (unlink(module) || unlink(native) ||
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
    native[0] = '\0';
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
    if (tbset_copy && *tbset_copy) unlink(tbset_copy);
    if (config_path) {
        unlink(config_path);
        g_free(config_path);
    }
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
    g_free(native);
    g_free(module);
    g_free(temporary_dir);
    return status ? -1 : 0;
}

static int process_request(const LatcdConfig *config, int source_fd,
                           int tbset_fd,
                           const LatcdEffectiveConfig *effective,
                           LatcdResponseV2 *response)
{
    char error[sizeof(response->message)] = {0};
    char *temporary_dir = g_build_filename(config->cache_dir, ".tmp", NULL);
    char *snapshot = NULL;
    char *tbset = NULL;
    char *canonical = NULL;
    int result = -1;
    if (!effective || !effective->bytes || tbset_fd < 0) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message,
                  "one-shot compilation requires an effective configuration and TB set",
                  sizeof(response->message));
        goto out;
    }
    if (ensure_private_directory(config->cache_dir, error, sizeof(error)) ||
        ensure_private_directory(temporary_dir, error, sizeof(error))) {
        response->status = LATCD_STATUS_IO_ERROR;
        goto out;
    }
    struct stat identity;
    if (snapshot_source(source_fd, temporary_dir, config->max_input, &snapshot,
                        response->source_sha256, &identity,
                        error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_SOURCE;
        goto out;
    }
    uint64_t cached_sequence = 0;
    if (configured_cache_hit(config, response->source_sha256, effective,
                             tbset_fd, &cached_sequence)) {
        response->status = LATCD_STATUS_OK;
        response->accepted_sequence = cached_sequence;
        response->published_sequence = cached_sequence;
        g_strlcpy(response->message, "cache hit", sizeof(response->message));
        result = 0;
        goto out;
    }
    publish_file_identity(config, false, &identity, response->source_sha256);
    if (snapshot_tbset(tbset_fd, snapshot, temporary_dir,
                       response->source_sha256, &tbset,
                       error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        goto out;
    }
    if (merge_tbset(config, response->source_sha256, tbset, &canonical, NULL,
                    error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        goto out;
    }
    const char *complete = canonical ? canonical : tbset;
    result = publish_snapshot(config, 0, effective, snapshot,
                              complete, complete, response->source_sha256,
                              0, false, response, NULL);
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
    g_free(job);
}

static bool configured_cache_hit(const LatcdConfig *config,
                                 const uint8_t source[32],
                                 const LatcdEffectiveConfig *effective,
                                 int tbset_fd, uint64_t *published_sequence)
{
    if (!config || !source || !effective || !effective->bytes ||
        tbset_fd < 0) {
        return false;
    }
    char source_hex[65], error[128] = {0};
    digest_hex(source, source_hex);
    LatcdCurrentManifest manifest = {0};
    LatTbKeySet requested = {0}, published = {0}, missing = {0};
    LatAotModuleInfoV2 info;
    pthread_mutex_lock(&cache_lock);
    bool valid = !current_manifest_read(config, source_hex, &manifest) &&
                 *manifest.tbset &&
                 manifest_config_matches(&manifest, effective->digest);
    char *module_path = NULL, *native_path = NULL, *published_path = NULL;
    if (valid) {
        module_path = g_build_filename(config->cache_dir, manifest.module, NULL);
        native_path = g_build_filename(config->cache_dir, manifest.native, NULL);
        published_path = g_build_filename(config->cache_dir, manifest.tbset, NULL);
        valid = cached_module_inspect(module_path, source, effective->digest,
                                      &info) &&
                !access(native_path, R_OK) &&
                !access(published_path, R_OK);
    }
    uint32_t flags = source_key_flags();
    if (valid) {
        valid = !lat_tb_key_set_read_fd_mode(tbset_fd, source, flags, &requested,
                                             error, sizeof(error)) &&
                !lat_tb_key_set_read_file_mode(published_path, source, NULL,
                                               flags, &published,
                                               error, sizeof(error)) &&
                !lat_tb_key_set_difference(&requested, &published, &missing,
                                           error, sizeof(error)) &&
                !missing.count &&
                !lat_aot_v2_module_validate_tbset_file(module_path,
                                                       published_path,
                                                       error, sizeof(error));
    }
    if (valid && published_sequence) {
        *published_sequence = manifest.published_sequence;
    }
    pthread_mutex_unlock(&cache_lock);
    g_free(published_path);
    g_free(native_path);
    g_free(module_path);
    lat_tb_key_set_destroy(&requested);
    lat_tb_key_set_destroy(&published);
    lat_tb_key_set_destroy(&missing);
    current_manifest_clear(&manifest);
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
        ",\"config_migrations\":%" PRIu64
        ",\"config_migration_reuse\":%" PRIu64
        ",\"config_migration_partial\":%" PRIu64
        ",\"config_migration_full\":%" PRIu64
        ",\"config_migration_retained_keys\":%" PRIu64
        ",\"config_migration_compile_keys\":%" PRIu64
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
        ",\"cache_owner_pid\":%ld}\n",
        service->requests, service->queued, service->deduplicated,
        service->cache_hits, service->compiled, service->failed,
        service->negative_hits, service->queue_full, service->queue->len,
        service->queued_bytes,
        g_hash_table_size(service->active),
        g_hash_table_size(service->running_sources), service->config->workers,
        service->source_snapshots, service->source_reuses,
        service->config_migrations, service->config_migration_reuse,
        service->config_migration_partial, service->config_migration_full,
        service->config_migration_retained_keys,
        service->config_migration_compile_keys,
        service->config->max_cache_bytes,
        service->session_attaches, service->session_heartbeats,
        service->session_detaches, service->session_leases_expired,
        service->session_close_events, service->sessions_active,
        service->sessions_closed,
        session_participant_count_locked(service),
        service->deferred ? g_hash_table_size(service->deferred) : 0,
        service->deferred_bytes,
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
                                             uint64_t candidate_work)
{
    GHashTableIter iterator;
    gpointer value;
    bool dominated = false;
    g_hash_table_iter_init(&iterator, service->active);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdJob *job = value;
        if (job == candidate || !job->running) continue;
        uint64_t running_work = job->work_score ?
            job->work_score : job_work_score(job);
        bool dominates = running_work / LATCD_DOMINANT_WORK_RATIO >= candidate_work;
        dominated |= dominates;
        if (dominated) break;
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
    uint32_t threads = 0;
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->active);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdJob *job = value;
        if (job->running) {
            threads += job->compiler_threads;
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
    uint32_t compiler_threads = compiler_thread_count(service->config,
                                                       best->tbset);
    if (closed_batch && pending_tail_count == 0 && running_threads == 0) {
        compiler_threads = MIN(online, 8u);
    }
    bool competing = dominated_by_running_job_locked(service, best, best_work);
    if (competing) compiler_threads = MIN(compiler_threads, LATCD_COMPETING_THREADS);
    compiler_threads = MIN(compiler_threads, online - running_threads);
    if (getenv("LATCD_COMPILE_TIMING")) {
        fprintf(stderr,
                "latcd: timing scheduler decision source=%s"
                " pending_tail=%u running_threads=%u online=%u"
                " compiler_threads=%u\n",
                best->source_key, pending_tail_count, running_threads,
                online, compiler_threads);
    }
    g_ptr_array_remove_index(service->queue, selected);
    service->queued_bytes -= best->source_size;
    best->work_score = best_work;
    best->exclusive = exclusive;
    best->compiler_threads = compiler_threads;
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
    LatcdSourceState *state = source_state_locked(service, job->source_key);
    state->failed_sequence = MAX(state->failed_sequence, job->accepted_sequence);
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
        bool config_mismatch = false;
        int64_t compile_keys = -1;
        int64_t delta_keys = -1;
        int result = 0;
        if (!job->effective.bytes) {
            result = fail(error, sizeof(error),
                          "queued job has no effective configuration");
        } else if (job->tbset && !job->tbset_canonical) {
            result = merge_tbset(service->config, job->digest, job->tbset,
                                 &canonical, NULL, error, sizeof(error));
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
                    tbset_fd, job->snapshot, temporary_dir, job->digest,
                    &stable_tbset, error, sizeof(error));
            }
            if (tbset_fd >= 0) close(tbset_fd);
            g_free(temporary_dir);
        }
        const char *compile_tbset = job->tbset_canonical ?
                                    stable_tbset :
                                    (canonical ? canonical : job->tbset);
        if (!result && compile_tbset) {
            result = prepare_compile_delta(
                service->config, job->digest, compile_tbset, &job->effective,
                &compile_delta, &has_base, &delta_empty, &config_mismatch,
                error, sizeof(error));
            /*
             * A published TB set only describes key coverage.  It must
             * not suppress recompilation when its current module was
             * removed, corrupted, or built by another code generator.
             */
            if (!result && delta_empty) {
                pthread_mutex_lock(&cache_lock);
                bool manifest_valid = persisted_manifest_valid(
                    service->config, job->source_key, job->digest,
                    job->effective.digest);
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
            measured = tbset_record_count(compile_delta ? compile_delta :
                                          compile_tbset, job->digest);
            delta_keys = measured == UINT64_MAX ? -1 : (int64_t)measured;
        }
        job->publish_started_at_us = g_get_monotonic_time();
        if (!result && !delta_empty) {
            result = publish_snapshot(service->config, worker->index,
                                      &job->effective, job->snapshot,
                                      compile_delta ? compile_delta :
                                      compile_tbset,
                                      compile_tbset,
                                      job->digest,
                                      job->compile_sequence, config_mismatch,
                                      &response, job);
        } else if (!result) {
            int publish_result = publish_covered_tbset(
                service->config, &job->effective, compile_tbset, job->digest,
                job->compile_sequence, &response);
            if (publish_result > 0) {
                job->covered_fallbacks++;
                result = publish_snapshot(
                    service->config, worker->index, &job->effective,
                    job->snapshot, compile_tbset, compile_tbset,
                    job->digest,
                    job->compile_sequence, false, &response, job);
            } else {
                result = publish_result;
            }
        }
        job->publish_finished_at_us = g_get_monotonic_time();
        job->finished_at_us = job->publish_finished_at_us;
        if (job->migration_has_report && !result &&
            strcmp(job->migration_mode, "full")) {
            delta_keys = job->migration_compile_keys > INT64_MAX ? -1 :
                         (int64_t)job->migration_compile_keys;
        }
        if (job->migration_has_report) {
            fprintf(stderr,
                    "latcd: migration source=%s status=%s mode=%s"
                    " fallback=%s changed_fields=0x%" PRIx64
                    " retained_tus=%" PRIu64 " affected_tus=%" PRIu64
                    " retained_keys=%" PRIu64 " compile_keys=%" PRIu64 "\n",
                    job->source_key, result ? "failed" : "published",
                    job->migration_mode, job->migration_fallback,
                    job->migration_changed_fields, job->migration_retained_tus,
                    job->migration_affected_tus, job->migration_retained_keys,
                    job->migration_compile_keys);
        }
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
            const char *mode = covered_job ? "covered" :
                (incremental_job ? "incremental" : "initial");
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
        if (!result && job->migration_has_report) {
            service->config_migrations++;
            if (!strcmp(job->migration_mode, "reuse")) {
                service->config_migration_reuse++;
            } else if (!strcmp(job->migration_mode, "partial")) {
                service->config_migration_partial++;
            } else {
                service->config_migration_full++;
            }
            service->config_migration_retained_keys +=
                job->migration_retained_keys;
            service->config_migration_compile_keys +=
                job->migration_compile_keys;
        }
        g_hash_table_remove(service->running_sources, job->source_key);
        LatcdSourceState *source_state = source_state_locked(
            service, job->source_key);
        if (!result) {
            service->compiled++;
            uint64_t published_sequence = job->dirty ?
                job->compile_sequence : job->accepted_sequence;
            if (published_sequence > source_state->published_sequence) {
                source_state->published_sequence = published_sequence;
            }
            if (source_state->failed_sequence <= published_sequence) {
                source_state->failed_sequence = 0;
            }
            if (job->flush_sequence <= published_sequence) {
                job->flush_sequence = 0;
            }
            g_hash_table_remove(service->negative, job->key);
        } else {
            service->failed++;
            /* This failed job is removed, including requests accepted while
             * it was running. None can wait for a nonexistent retry job. */
            journal_receipt_admission_failed_locked(service, job);
            mark_job_failed_locked(service, job);
            negative_record_locked(service, job->key, response.status);
            fprintf(stderr, "latcd: job %s failed status=%d: %s\n",
                    job->key, response.status,
                    response.message[0] ? response.message : "unknown error");
        }
        if (!result && job->tbset_canonical && job->dirty) {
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
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, service->deferred);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        LatcdJob *job = value;
        if (strcmp(job->source_key, source_key)) {
            continue;
        }
        int64_t now = g_get_monotonic_time();
        if (job->ready_at_us != 0) job->eligible_at_us = now;
        job->ready_at_us = 0;
        if (compile_timing_enabled()) {
            fprintf(stderr,
                    "latcd: timing deferred event=ready source=%s "
                    "session=%016" PRIx64 " monotonic_us=%" PRIi64 "\n",
                    job->key, session_id, now);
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
                                    const uint8_t digest[32],
                                    const uint8_t *expected_config)
{
    LatcdCurrentManifest manifest = {0};
    uint8_t config_digest[32];
    int valid = !current_manifest_read(config, source_key, &manifest) &&
                manifest.config_sha256 &&
                digest_from_hex(manifest.config_sha256, config_digest) &&
                (!expected_config ||
                 !memcmp(expected_config, config_digest, sizeof(config_digest)));
    char *module = valid ? g_build_filename(config->cache_dir,
                                             manifest.module, NULL) : NULL;
    char *native = valid ? g_build_filename(config->cache_dir,
                                             manifest.native, NULL) : NULL;
    char *tbset = valid && *manifest.tbset ?
        g_build_filename(config->cache_dir, manifest.tbset, NULL) : NULL;
    LatAotModuleInfoV2 info;
    char native_error[128] = {0};
    valid = valid && cached_module_inspect(module, digest, config_digest, &info) &&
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
        if (strlen(name) != 70 || strcmp(name + 64, ".tbset")) {
            continue;
        }
        char source_key[65];
        memcpy(source_key, name, 64);
        source_key[64] = '\0';
        uint8_t digest[32];
        if (hex_digest(source_key, digest)) {
            continue;
        }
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
        uint32_t key_flags = source_key_flags();
        int known_valid = !lat_tb_key_set_read_file_mode(
            known_path, digest, NULL, key_flags, &known, error, sizeof(error));
        int fully_published = known_valid && published_path &&
            !lat_tb_key_set_read_file_mode(published_path, digest, NULL,
                                          key_flags, &published, error, sizeof(error)) &&
            !lat_tb_key_set_difference(&known, &published, &missing,
                                       error, sizeof(error)) &&
            !missing.count && persisted_manifest_valid(
                service->config, source_key, digest, NULL);
        if (known_valid) {
            LatcdSourceState *state = source_state_locked(service, source_key);
            state->accepted_sequence = MAX(state->accepted_sequence, known.sequence);
            state->runtime_accepted_sequence =
                MAX(state->runtime_accepted_sequence, known.sequence);
            if (fully_published) {
                state->published_sequence =
                    MAX(state->published_sequence, known.sequence);
            } else {
                state->failed_sequence = MAX(state->failed_sequence, known.sequence);
            }
            service->next_sequence = MAX(service->next_sequence, known.sequence);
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

static int decode_effective_config(const void *bytes, size_t size,
                                LatcdEffectiveConfig *effective,
                                char *error, size_t error_size)
{
    uint8_t build[32];
    if (strlen(LATC_BUILD_ID) != 64 || hex_digest(LATC_BUILD_ID, build)) {
        return fail(error, error_size, "invalid translation configuration build identity");
    }
    LatTranslationConfig parsed;
    if (lat_translation_config_decode(bytes, size, build, &parsed, error, error_size)) {
        return -1;
    }
    if (!parsed.compatibility_complete || parsed.native_replay_domain ||
        parsed.guest_abi != LAT_CONFIG_ABI_X86_64 ||
        parsed.values[LAT_CONFIG_LEGACY_AOT] || parsed.values[LAT_CONFIG_PARALLEL] != 1) {
        return fail(error, error_size,
                    "configuration is not an effective AOT v2 runner snapshot");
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
    ssize_t length = read_config_file(config->deferred_config, bytes, sizeof(bytes));
    if (length < 0) {
        return fail(error, size, "cannot read deferred key configuration");
    }
    LatcdEffectiveConfig effective = {0};
    if (decode_effective_config(bytes, length, &effective, error, size)) {
        return -1;
    }
    g_bytes_unref(effective.bytes);
    g_autofree char *path = g_build_filename(config->cache_dir, LATCD_DEFERRED_CONFIG, NULL);
    ssize_t saved = read_config_file(path, previous, sizeof(previous));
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

static int read_effective_config(int fd, LatcdEffectiveConfig *effective,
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
        return fail(error, error_size,
                    "invalid or unsealed effective configuration");
    }
    ssize_t count;
    do {
        count = pread(fd, bytes, st.st_size, 0);
    } while (count < 0 && errno == EINTR);
    if (count != st.st_size) {
        return fail(error, error_size,
                    "cannot read effective configuration identity");
    }
    return decode_effective_config(bytes, count, effective, error, error_size);
}

static int configured_request_identity(int config_fd,
                                       LatcdEffectiveConfig *effective,
                                       LatcdResponseV2 *response)
{
    response->status = LATCD_STATUS_BAD_REQUEST;
    return read_effective_config(config_fd, effective, response->message,
                                 sizeof(response->message));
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
                                const char *temporary_dir,
                                uint8_t digest[32], struct stat *identity)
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
    pthread_mutex_lock(&service->lock);
    GHashTable *tables[] = {service->active, service->deferred};
    for (size_t table_index = 0;
         !path && table_index < G_N_ELEMENTS(tables); table_index++) {
        if (!tables[table_index]) continue;
        GHashTableIter iterator;
        gpointer value;
        g_hash_table_iter_init(&iterator, tables[table_index]);
        while (g_hash_table_iter_next(&iterator, NULL, &value)) {
            LatcdJob *job = value;
            if (!metadata_equal(&before, &job->source_identity)) continue;
            path = pin_source_snapshot(job->snapshot, temporary_dir);
            if (path) {
                memcpy(digest, job->digest, 32);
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
    return path;
}

static void service_defer_request_locked(
    LatcdService *service, uint64_t session_id, const char key[130],
    const char source_key[65], const struct stat *identity, char *snapshot,
    char *tbset, bool tbset_canonical,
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

static void service_record_cache_hit_locked(LatcdService *service,
                                            const char source_key[65],
                                            const char key[130],
                                            uint64_t sequence,
                                            bool source_reused,
                                            LatcdResponseV2 *response)
{
    service->requests++;
    if (source_reused) service->source_reuses++;
    else service->source_snapshots++;
    service->cache_hits++;
    LatcdSourceState *state = source_state_locked(service, source_key);
    state->accepted_sequence = MAX(state->accepted_sequence, sequence);
    state->runtime_accepted_sequence =
        MAX(state->runtime_accepted_sequence, sequence);
    state->published_sequence = MAX(state->published_sequence, sequence);
    service->next_sequence = MAX(service->next_sequence, sequence);
    response->status = LATCD_STATUS_OK;
    response->accepted_sequence = sequence;
    response->published_sequence = sequence;
    snprintf(response->message, sizeof(response->message), "cache hit: %s", key);
    write_stats_locked(service);
}

static int service_queue_request_configured(LatcdService *service, int source_fd,
                                 int tbset_fd,
                                 const LatcdRequestV2 *request,
                                 const LatcdEffectiveConfig *effective,
                                 const uint8_t *journal_source,
                                 LatcdResponseV2 *response)
{
    response_init(response, request->request_id);
    if (!effective || !effective->bytes) {
        response->status = LATCD_STATUS_INVALID_MODULE;
        g_strlcpy(response->message,
                  "cache requests require an effective configuration",
                  sizeof(response->message));
        return -1;
    }
    if (tbset_fd < 0) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, "missing TB key set descriptor",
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
    snapshot = reuse_known_source(service, source_fd, temporary_dir,
                                  response->source_sha256, &identity);
    bool source_reused = snapshot != NULL;
    if (!snapshot && snapshot_source(source_fd, temporary_dir,
                        service->config->max_input, &snapshot,
                        response->source_sha256, &identity,
                        error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_SOURCE;
        g_strlcpy(response->message, error, sizeof(response->message));
        g_free(temporary_dir);
        return -1;
    }
    if (journal_source &&
        memcmp(response->source_sha256, journal_source, 32)) {
        response->status = LATCD_STATUS_BAD_SOURCE;
        g_strlcpy(response->message, "journal source identity mismatch",
                  sizeof(response->message));
        unlink(snapshot);
        g_free(snapshot);
        g_free(temporary_dir);
        return -1;
    }
    char source_key[65], config_key[65], key[130];
    digest_hex(response->source_sha256, source_key);
    digest_hex(effective->digest, config_key);
    snprintf(key, sizeof(key), "%s-%s", source_key, config_key);
    uint64_t cached_sequence = 0;
    if (configured_cache_hit(service->config, response->source_sha256,
                             effective, tbset_fd, &cached_sequence)) {
        pthread_mutex_lock(&service->lock);
        service_record_cache_hit_locked(service, source_key, key,
                                        cached_sequence, source_reused,
                                        response);
        pthread_mutex_unlock(&service->lock);
        unlink(snapshot);
        g_free(snapshot);
        g_free(temporary_dir);
        return 0;
    }
    if (!source_reused) {
        publish_file_identity(service->config, false, &identity,
                              response->source_sha256);
    }
    if (snapshot_tbset(tbset_fd, snapshot, temporary_dir,
                       response->source_sha256, &tbset,
                       error, sizeof(error))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response->message, error, sizeof(response->message));
        unlink(snapshot);
        g_free(snapshot);
        g_free(temporary_dir);
        return -1;
    }
    bool tbset_canonical = false;
    bool tbset_changed = false;
    if (tbset) {
        char *canonical = NULL;
        if (merge_tbset(service->config, response->source_sha256, tbset,
                        &canonical, &tbset_changed, error, sizeof(error))) {
            response->status = LATCD_STATUS_BAD_REQUEST;
            g_strlcpy(response->message, error, sizeof(response->message));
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
    g_clear_pointer(&temporary_dir, g_free);
    struct stat snapshot_status;
    if (stat(snapshot, &snapshot_status) || snapshot_status.st_size < 0) {
        response->status = LATCD_STATUS_IO_ERROR;
        g_strlcpy(response->message, "cannot inspect source snapshot",
                  sizeof(response->message));
        unlink(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(snapshot);
        g_free(tbset);
        return -1;
    }
    uint64_t source_size = snapshot_status.st_size;
    pthread_mutex_lock(&service->lock);
    if (configured_cache_hit(service->config, response->source_sha256,
                             effective, tbset_fd, &cached_sequence)) {
        service_record_cache_hit_locked(service, source_key, key,
                                        cached_sequence, source_reused,
                                        response);
        pthread_mutex_unlock(&service->lock);
        unlink(snapshot);
        g_free(snapshot);
        if (tbset && !tbset_canonical) unlink(tbset);
        g_free(tbset);
        g_free(temporary_dir);
        return 0;
    }
    service->requests++;
    if (source_reused) service->source_reuses++;
    else service->source_snapshots++;
    LatcdSourceState *source_state = source_state_locked(service, source_key);
    uint64_t accepted_sequence = ++service->next_sequence;
    uint64_t previous_accepted = source_state->accepted_sequence;
    source_state->accepted_sequence = accepted_sequence;
    response->accepted_sequence = accepted_sequence;
    response->published_sequence = source_state->published_sequence;
    bool session_request = request->operation == LATCD_OP_SUBMIT_SESSION_KEYS;
    bool deferred_journal = journal_source != NULL &&
        (service->config->deferred_auto || service->config->deferred_config);
    bool active_exists = g_hash_table_contains(service->active, key);
    bool deferred_exists = g_hash_table_contains(service->deferred, key);
    if (((session_request || deferred_journal) && !active_exists) ||
        deferred_exists) {
        service_defer_request_locked(
            service, session_request ? request->request_id : 0,
            key, source_key, &identity,
            snapshot, tbset, tbset_canonical, source_size, accepted_sequence,
            request_arrived_at_us, tbset_changed, request, effective,
            deferred_journal && !service->config->deferred_auto, response);
        pthread_mutex_unlock(&service->lock);
        return 0;
    }
    if (active_exists) {
        LatcdJob *active = g_hash_table_lookup(service->active, key);
        if (tbset_canonical && tbset_changed && active) {
            int64_t now = g_get_monotonic_time();
            active->dirty_merges++;
            if (active->running) {
                if (!active->dirty) active->batch_started_at_us = now;
                active->dirty = true;
            }
            /* Auto-Deferred receipts were already admitted under the lease. */
            if ((deferred_journal && service->config->deferred_auto) ||
                active->flush_sequence > (active->running ?
                                          active->compile_sequence : 0)) {
                active->ready_at_us = 0;
                active->eligible_at_us = now;
                if (!active->running) {
                    pthread_cond_broadcast(&service->ready);
                }
            } else if (service->config->flush_only) {
                active->ready_at_us = INT64_MAX;
                active->eligible_at_us = INT64_MAX;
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
        service->deduplicated++;
        source_state->runtime_accepted_sequence = accepted_sequence;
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
    job->effective = *effective;
    g_bytes_ref(job->effective.bytes);
    g_strlcpy(job->key, key, sizeof(job->key));
    g_strlcpy(job->source_key, source_key, sizeof(job->source_key));
    memcpy(job->digest, response->source_sha256, sizeof(job->digest));
    job->priority = request->priority;
    job->sequence = accepted_sequence;
    job->accepted_sequence = accepted_sequence;
    job->source_size = source_size;
    job->batch_started_at_us = g_get_monotonic_time();
    job->request_arrived_at_us = request_arrived_at_us;
    job->ready_at_us = service->config->flush_only ? INT64_MAX :
                       job->batch_started_at_us + LATCD_BATCH_QUIET_US;
    job->eligible_at_us = job->ready_at_us;
    g_ptr_array_add(service->queue, job);
    service->queued_bytes += source_size;
    g_hash_table_insert(service->active, g_strdup(key), job);
    service->queued++;
    source_state->runtime_accepted_sequence = accepted_sequence;
    response->status = LATCD_STATUS_OK;
    snprintf(response->message, sizeof(response->message), "queued: %s", key);
    write_stats_locked(service);
    pthread_cond_signal(&service->ready);
    pthread_mutex_unlock(&service->lock);
    return 0;
}

static void configured_submit_request(LatcdService *service, int source_fd,
                                     int tbset_fd, int config_fd,
                                     const LatcdRequestV2 *request,
                                     LatcdResponseV2 *response)
{
    LatcdEffectiveConfig effective = {0};
    response_init(response, request->request_id);
    if (configured_request_identity(config_fd, &effective, response)) return;
    service_queue_request_configured(service, source_fd, tbset_fd, request,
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
    g_autofree char *deferred_path = deferred ? g_build_filename(config->cache_dir,
        LATCD_DEFERRED_CONFIG, NULL) : NULL;
    if (deferred) {
        deferred_size = read_config_file(deferred_path, deferred_bytes, sizeof(deferred_bytes));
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
                fprintf(stderr, "latcd: skipping journal %s: original image unavailable\n", name);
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
            if (skip_unchanged && unchanged) {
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
            int result;
            uint8_t registered_source[32] = {0};
            if (path_backed && !deferred) {
                response_init(&item, request.request_id);
                result = fail(item.message, sizeof(item.message),
                              "path-backed journals require deferred mode");
            } else {
                LatcdEffectiveConfig effective = {0};
                response_init(&item, request.request_id);
                uint8_t encoded[LATCD_JOURNAL_CONFIG_LIMIT];
                size_t size = 0;
                result = latcd_journal_read_config(
                    directory, name, build, codegen, encoded, &size,
                    registered_source, item.message, sizeof(item.message));
                if (!result && deferred &&
                    (size != (size_t)deferred_size ||
                     memcmp(encoded, deferred_bytes, size))) {
                    result = fail(item.message, sizeof(item.message),
                                  "incompatible deferred image journal");
                }
                if (!result) {
                    result = decode_effective_config(
                        encoded, size, &effective, item.message,
                        sizeof(item.message));
                }
                if (!result) {
                    result = service_queue_request_configured(
                        service, source, receipt, &request, &effective,
                        registered_source, &item);
                    g_clear_pointer(&effective.bytes, g_bytes_unref);
                    if (!result && !item.accepted_sequence) result = -1;
                }
            }
            accepted = MAX(accepted, item.accepted_sequence);
            published = MAX(published, item.published_sequence);
            const uint8_t empty_digest[32] = {0};
            if (result && path_backed && item.status == LATCD_STATUS_BAD_SOURCE &&
                memcmp(item.source_sha256, empty_digest, 32) &&
                memcmp(item.source_sha256, registered_source, 32)) {
                fprintf(stderr, "latcd: skipping journal %s: original image changed\n", name);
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
        snprintf(response->message, sizeof(response->message),
                 "receipts=%u keys=%llu queued=%u failures=%u: ", count,
                 (unsigned long long)received, queued, failures);
        g_strlcat(response->message,
                  error[0] ? error : "receipt admission failed",
                  sizeof(response->message));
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
                                     uint64_t runtime_target)
{
    (void)service;
    (void)source_key;
    if (!state || state->published_sequence >= runtime_target) return 1;
    if (state->failed_sequence >= runtime_target) return -1;
    return 0;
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
                        response->source_sha256,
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
            state, target->runtime_sequence);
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
    int config_fd = -1;
    LatcdEffectiveConfig effective = {0};
    LatcdResponseV2 response = {
        .magic = LATCD_RESPONSE_MAGIC,
        .version = LATCD_PROTOCOL_VERSION,
        .size = sizeof(response),
    };
    if (client < 0 || !peer_is_current_user(client) ||
        latcd_receive_request_with_config(client, &request, &source, &tbset,
                                          &config_fd, NULL, error,
                                          sizeof(error))) {
        response.status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response.message, error[0] ? error : "accept failed",
                  sizeof(response.message));
    } else if (request.operation != LATCD_OP_SUBMIT_KEYS) {
        response.request_id = request.request_id;
        response.status = LATCD_STATUS_BAD_REQUEST;
        g_strlcpy(response.message, "flush requires --serve mode",
                  sizeof(response.message));
    } else {
        response.request_id = request.request_id;
        if (!configured_request_identity(config_fd, &effective, &response)) {
            process_request(config, source, tbset, &effective, &response);
        }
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
    if (config_fd >= 0) {
        close(config_fd);
    }
    g_clear_pointer(&effective.bytes, g_bytes_unref);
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
    LatcdEffectiveConfig effective = {0};
    if (read_effective_config(config_fd, &effective, response->message,
                              sizeof(response->message))) {
        response->status = LATCD_STATUS_BAD_REQUEST;
        return;
    }
    g_bytes_unref(effective.bytes);
    uint8_t build[32], codegen[32];
    char error[sizeof(response->message)] = {0};
    char *temporary = g_build_filename(config->cache_dir, ".tmp", NULL);
    char *snapshot = NULL;
    expected_codegen_id(codegen);
    if (journal_build_id(build) || snapshot_source(source, temporary, config->max_input,
            &snapshot, response->source_sha256, NULL, error, sizeof(error))) {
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
        .journal_receipts = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, g_free),
        .sessions = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                           g_free, session_free),
        .deferred = g_hash_table_new_full(g_str_hash, g_str_equal,
                                           g_free, NULL),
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
        .exclusive_worker = UINT32_MAX,
    };
    load_persisted_source_states(&service);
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
        g_hash_table_destroy(service.journal_receipts);
        g_hash_table_destroy(service.deferred);
        g_hash_table_destroy(service.sessions);
        return 1;
    }
    pthread_mutex_lock(&service.lock);
    write_stats_locked(&service);
    pthread_mutex_unlock(&service.lock);
    bool deferred = config->deferred_auto || config->deferred_config;
    bool recover_deferred = config->deferred_auto && recovered_journals;
    if (recovered_journals && !deferred) {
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
        finish_flush_requests(&service, pending_flushes, false);
        if (!deferred || config->deferred_auto) {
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
            } else if (request.operation == LATCD_OP_SUBMIT_KEYS ||
                       request.operation == LATCD_OP_SUBMIT_SESSION_KEYS) {
                configured_submit_request(&service, source, tbset, effective,
                                          &request, &response);
            } else {
                response.status = LATCD_STATUS_BAD_REQUEST;
                g_strlcpy(response.message,
                          "channel only accepts runtime keys or journal operations",
                          sizeof(response.message));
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
        } else if (request.operation == LATCD_OP_SUBMIT_KEYS ||
                   request.operation == LATCD_OP_SUBMIT_SESSION_KEYS) {
            configured_submit_request(&service, source, tbset, effective,
                                      &request, &response);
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
        } else {
            response_init(&response, request.request_id);
            if (pending_flushes->len >= LATCD_MAX_FLUSHES) {
                response.status = LATCD_STATUS_QUEUE_FULL;
                g_strlcpy(response.message, "too many pending flush requests",
                          sizeof(response.message));
            } else if (deferred ?
                       admit_deferred_journals(config, &service, journal_build,
                                               journal_codegen, false, false,
                                               &response) :
                       journal_queue_receipts(config, &service, journal_build,
                                              journal_codegen, false,
                                              &response)) {
                /* Never publish a flush barrier that missed a committed journal. */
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
    g_hash_table_destroy(service.journal_receipts);
    g_hash_table_destroy(service.deferred);
    g_hash_table_destroy(service.sessions);
    g_free(worker_args);
    g_free(service.workers);
    pthread_cond_destroy(&service.ready);
    pthread_mutex_destroy(&service.lock);
    return 0;
}

static int open_sealed_config_file(const char *path, char *error,
                                   size_t error_size)
{
    const size_t limit = LAT_TRANSLATION_CONFIG_HEADER_SIZE +
        8u * (LAT_CONFIG_FIELD_COUNT + LAT_TRANSLATION_CONFIG_FEATURE_LIMIT);
    int input = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    struct stat status;
    if (input < 0 || fstat(input, &status) || !S_ISREG(status.st_mode) ||
        status.st_size < (off_t)LAT_TRANSLATION_CONFIG_HEADER_SIZE ||
        status.st_size > (off_t)limit) {
        int saved = errno;
        if (input >= 0) close(input);
        errno = input < 0 ? saved : EINVAL;
        return fail(error, error_size, "invalid effective configuration file: %s",
                    strerror(errno));
    }
    int output = memfd_create("latcd-command-config",
                              MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (output < 0) {
        int saved = errno;
        close(input);
        errno = saved;
        return fail(error, error_size, "cannot create sealed configuration: %s",
                    strerror(errno));
    }
    uint8_t buffer[8192];
    off_t offset = 0;
    bool ok = true;
    while (ok && offset < status.st_size) {
        size_t wanted = MIN(sizeof(buffer), (size_t)(status.st_size - offset));
        ssize_t count;
        do {
            count = pread(input, buffer, wanted, offset);
        } while (count < 0 && errno == EINTR);
        if (count != (ssize_t)wanted) {
            ok = false;
            break;
        }
        size_t written = 0;
        while (written < wanted) {
            ssize_t n = write(output, buffer + written, wanted - written);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                ok = false;
                break;
            }
            written += (size_t)n;
        }
        offset += (off_t)written;
    }
    close(input);
    if (ok && !fcntl(output, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW |
                     F_SEAL_SHRINK | F_SEAL_SEAL)) {
        return output;
    }
    int saved = errno ? errno : EIO;
    close(output);
    errno = saved;
    return fail(error, error_size, "cannot seal effective configuration: %s",
                strerror(errno));
}

static int run_client_request(const char *socket_path, uint32_t operation,
                              const char *source_path,
                              const char *tbset_path,
                              const char *config_path, uint32_t priority)
{
    int source = source_path ? open(source_path, O_RDONLY | O_CLOEXEC) : -1;
    int tbset = tbset_path ? open(tbset_path, O_RDONLY | O_CLOEXEC) : -1;
    char error[256] = {0};
    int config_fd = config_path ?
        open_sealed_config_file(config_path, error, sizeof(error)) : -1;
    int client = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    int expected_fds = operation == LATCD_OP_SUBMIT_KEYS ? 2 :
                       operation == LATCD_OP_FLUSH_SOURCE ? 1 : 0;
    if ((expected_fds >= 1 && source < 0) ||
        (expected_fds == 2 && tbset < 0) ||
        (expected_fds == 2 && config_fd < 0) ||
        (expected_fds != 2 && config_fd >= 0) || client < 0) {
        if (!error[0]) {
            snprintf(error, sizeof(error), "cannot open request input: %s",
                     strerror(errno));
        }
        fprintf(stderr, "latcd: %s\n", error);
        if (source >= 0) close(source);
        if (tbset >= 0) close(tbset);
        if (config_fd >= 0) close(config_fd);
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
        if (config_fd >= 0) close(config_fd);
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
        if (config_fd >= 0) close(config_fd);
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
    LatcdResponseV2 response;
    int result = latcd_send_request_with_config(client, source, tbset,
                                                config_fd, -1, &request,
                                                error, sizeof(error)) ||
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
    if (config_fd >= 0) close(config_fd);
    close(client);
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
            " [--workers N] [--flush-only]"
            " [--exact-pack-ranges|--no-exact-pack-ranges] [--idle-seconds N]"
            " [--auto-deferred-keys|--deferred-keys CONFIG]"
            " [--session-lease-ms N] [--session-close-ms N] [--daemonize]"
            " [--cpu-seconds N] [--address-space BYTES]"
            " [--file-size BYTES] [--open-files N]\n"
            "  %s --submit --socket PATH --tbset FILE --translation-config FILE"
            " [--priority N] X86_SOURCE\n"
            "  %s --flush-source --socket PATH X86_SOURCE\n"
            "  %s --flush-all --socket PATH\n"
            "  %s --build-id\n",
            name, name, name, name, name, name);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--build-id")) {
        puts(LATC_BUILD_ID);
        return 0;
    }
    int once = 0, serve = 0, submit = 0, flush_source = 0, flush_all = 0;
    int daemonize = 0;
    enum { EXACT_PACK_AUTO, EXACT_PACK_RANGES, EXACT_PACK_CFG } exact_pack = EXACT_PACK_AUTO;
    const char *source = NULL;
    const char *tbset = NULL;
    const char *translation_config = NULL;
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
        else if (!strcmp(argv[i], "--flush-only")) config.flush_only = true;
        else if (!strcmp(argv[i], "--deferred-keys") && i + 1 < argc)
            config.deferred_config = argv[++i];
        else if (!strcmp(argv[i], "--auto-deferred-keys")) config.deferred_auto = true;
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
        else if (!strcmp(argv[i], "--tbset") && i + 1 < argc)
            tbset = argv[++i];
        else if (!strcmp(argv[i], "--translation-config") && i + 1 < argc)
            translation_config = argv[++i];
        else if ((submit || flush_source) && !source)
            source = argv[i];
        else { usage(argv[0]); return 2; }
    }
    if (once + serve + submit + flush_source + flush_all != 1 ||
        !config.socket_path) {
        usage(argv[0]);
        return 2;
    }
    if (submit) {
        if (!source || !tbset || !translation_config) {
            usage(argv[0]);
            return 2;
        }
        return run_client_request(config.socket_path, LATCD_OP_SUBMIT_KEYS,
                                  source, tbset, translation_config, priority);
    }
    if (flush_source) {
        if (!source || tbset || translation_config) {
            usage(argv[0]);
            return 2;
        }
        return run_client_request(config.socket_path, LATCD_OP_FLUSH_SOURCE,
                                  source, NULL, NULL, priority);
    }
    if (flush_all) {
        if (source || tbset || translation_config) {
            usage(argv[0]);
            return 2;
        }
        return run_client_request(config.socket_path, LATCD_OP_FLUSH_ALL,
                                  NULL, NULL, NULL, priority);
    }
    if (!config.workers) {
        config.workers = default_worker_count();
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
    bool ranges_supported = serve && config.flush_only;
    if (exact_pack == EXACT_PACK_RANGES && !ranges_supported) {
        fprintf(stderr, "latcd: --exact-pack-ranges requires --serve --flush-only\n");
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
