#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "lat-file-digest.h"
#include "tbplan.h"
#include "cfg-timing.h"
#include "plan-cfg.h"
#include "tbset.h"
#include "lat-tb-key-set.h"
#include "lat-aot-v2.h"
#include "latc-build-id.h"
#include "elf_image.h"
#include "module-inspect.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fail(char *error, size_t size, const char *format, ...)
{
    if (error && size) {
        va_list args;
        va_start(args, format);
        vsnprintf(error, size, format, args);
        va_end(args);
    }
    return -1;
}

static char *file_sha(const char *path, bool source)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | (source ? 0 : O_NOFOLLOW));
    struct stat status;
    if (fd < 0) return NULL;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode)) {
        close(fd);
        return NULL;
    }
    LatFileDigest *sum = lat_file_digest_new();
    unsigned char buffer[65536];
    ssize_t bytes;
    while ((bytes = read(fd, buffer, sizeof(buffer))) != 0) {
        if (bytes < 0) {
            if (errno == EINTR) continue;
            lat_file_digest_free(sum);
            close(fd);
            return NULL;
        }
        lat_file_digest_update(sum, buffer, bytes);
    }
    close(fd);
    char *result = g_strdup(lat_file_digest_get_hex(sum));
    lat_file_digest_free(sum);
    return result;
}

static bool parse_sha(const char *hex, uint8_t digest[32])
{
    if (!hex || strlen(hex) != 64) return false;
    for (size_t i = 0; i < 32; i++) {
        int high = g_ascii_xdigit_value(hex[2 * i]);
        int low = g_ascii_xdigit_value(hex[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        digest[i] = (high << 4) | low;
    }
    return true;
}

static void format_sha(const uint8_t digest[32], char hex[65])
{
    for (size_t i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
}

static int compare_key(const void *a, const void *b)
{
    const LatTbKey *left = a, *right = b;
    if (left->guest_rva != right->guest_rva)
        return left->guest_rva < right->guest_rva ? -1 : 1;
    return (left->flags > right->flags) - (left->flags < right->flags);
}

static void unique_keys(GArray *keys)
{
    g_array_sort(keys, compare_key);
    guint count = 0;
    for (guint i = 0; i < keys->len; i++) {
        LatTbKey key = g_array_index(keys, LatTbKey, i);
        if (!count || compare_key(&key, &g_array_index(keys, LatTbKey, count - 1)))
            g_array_index(keys, LatTbKey, count++) = key;
    }
    g_array_set_size(keys, count);
}

/* Identity is independent of shard boundaries, but includes provenance. */
static void hash_key(LatFileDigest *sum, unsigned kind, const LatTbKey *key)
{
    uint8_t type = kind;
    uint64_t pc = GUINT64_TO_LE(key->guest_rva);
    uint32_t flags = GUINT32_TO_LE(key->flags);
    lat_file_digest_update(sum, &type, sizeof(type));
    lat_file_digest_update(sum, (const guchar *)&pc, sizeof(pc));
    lat_file_digest_update(sum, (const guchar *)&flags, sizeof(flags));
}

static int plan_fsync(int fd, gint64 *sync_us)
{
    gint64 start = sync_us ? g_get_monotonic_time() : 0;
    int result = fsync(fd);
    if (sync_us) *sync_us += latc_cfg_timing_elapsed(start);
    return result;
}

static int save_shard(const char *directory, GKeyFile *manifest, size_t index,
                       unsigned kind, const LatTbKeySet *keys, uint32_t flags,
                       GPtrArray *created,
                       gint64 *sync_us, char *error, size_t error_size)
{
    char *name = g_strdup_printf("%s-%08zu.tbset", kind ? "static" : "required", index);
    char *path = g_build_filename(directory, name, NULL);
    char *group = g_strdup_printf("shard%zu", index);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    int result = fd < 0 ? fail(error, error_size, "cannot create plan shard") : 0;
    if (fd >= 0) {
        g_ptr_array_add(created, g_strdup(path));
        result = lat_tb_key_set_write_fd_mode(fd, keys, flags, error, error_size);
        if (!result && (fchmod(fd, 0400) || plan_fsync(fd, sync_us)))
            result = fail(error, error_size, "cannot synchronize plan shard");
        if (close(fd) && !result) result = fail(error, error_size, "cannot close plan shard");
    }
    char *sha = result ? NULL : file_sha(path, false);
    if (!result && !sha) result = fail(error, error_size, "cannot hash plan shard");
    if (!result) {
        g_key_file_set_string(manifest, group, "name", name);
        g_key_file_set_string(manifest, group, "mode", kind ? "exact-static" : "exact");
        g_key_file_set_string(manifest, group, "sha256", sha);
        g_key_file_set_uint64(manifest, group, "keys", keys->count);
    }
    g_free(sha);
    g_free(group);
    g_free(path);
    g_free(name);
    return result;
}

typedef struct StaticPlanInput {
    const char *raw_output;
    const uint8_t *config_digest;
    int timeout_ms;
    uint64_t sequence;
    unsigned cfg_workers;
} StaticPlanInput;

typedef struct PlanCfgWriter {
    CfgProgram graph;
    const char *path;
    const LatcPlanCfgIdentity *identity;
    LatcPlanCfgInfo *info;
    char error[512];
    gint64 elapsed_us;
    int status;
    gint completed;
} PlanCfgWriter;

static gpointer write_base_cfg(gpointer opaque)
{
    PlanCfgWriter *writer = opaque;
    gint64 started = latc_cfg_timing_start();
    writer->status = latc_plan_cfg_write(writer->path, writer->identity,
        &writer->graph, writer->info, writer->error, sizeof(writer->error));
    writer->elapsed_us = latc_cfg_timing_elapsed(started);
    g_atomic_int_set(&writer->completed, true);
    return NULL;
}

static void finish_base_cfg(GThread **thread, PlanCfgWriter *writer)
{
    if (*thread) {
        g_thread_join(*thread);
        *thread = NULL;
        g_free(writer->graph.tbs);
    }
}

static bool cfg_writer_has_headroom(size_t count)
{
    const uint64_t headroom_kib = UINT64_C(8) << 20;
    struct rlimit limit;
    if (count < 1 || count > (UINT64_C(256) << 20) / sizeof(CfgTb) ||
        g_get_num_processors() < 4 || getrlimit(RLIMIT_AS, &limit) ||
        (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < headroom_kib * 1024)) {
        return false;
    }
    FILE *file = fopen("/proc/meminfo", "re");
    if (!file) return false;
    bool enough = false;
    char line[256];
    while (fgets(line, sizeof(line), file)) {
        uint64_t available;
        if (sscanf(line, "MemAvailable: %" SCNu64 " kB", &available) == 1) {
            enough = available >= headroom_kib;
            break;
        }
    }
    fclose(file);
    return enough;
}

static int write_plan_static_tbset(const char *path, const char *source,
                                  const CfgProgram *program, uint64_t sequence,
                                  size_t *written, char *error, size_t error_size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return fail(error, error_size, "cannot reserve static plan TB set");
    close(fd);
    if (latc_tbset_write_static(path, source, program, sequence, written,
                                error, error_size)) {
        unlink(path);
        return -1;
    }
    return 0;
}

static int offline_plan_wait(const StaticPlanInput *gate, const char *source,
                             const CfgProgram *program, bool *parallel_artifact,
                             unsigned *admitted_workers,
                             char *error, size_t error_size)
{
    size_t written = 0;
    if (write_plan_static_tbset(gate->raw_output, source, program, 0, &written,
                                error, error_size)) {
        return -1;
    }
    if (printf("static_tb_keys=%zu\n", written) < 0 || fflush(stdout))
        return fail(error, error_size, "cannot report offline TB set readiness");

    struct pollfd control = {.fd = STDIN_FILENO, .events = POLLIN};
    gint64 deadline = g_get_monotonic_time() + 1000 * (gint64)gate->timeout_ms;
    for (;;) {
        gint64 remaining = deadline - g_get_monotonic_time();
        if (remaining <= 0)
            return fail(error, error_size, "offline plan gate timed out");
        int ready = poll(&control, 1, (remaining + 999) / 1000);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (control.revents & (POLLERR | POLLNVAL)))
            return fail(error, error_size, "cannot wait on offline plan gate");
        if (!ready) continue;
        char command;
        ssize_t count = read(control.fd, &command, 1);
        if (count < 0 && errno == EINTR) continue;
        bool parallel_closure = count == 1 && command >= '2' && command <= '4';
        if (count != 1 || (command != 'G' && command != 'P' && !parallel_closure))
            return fail(error, error_size, "offline plan cancelled before release");
        *parallel_artifact = command == 'P' || parallel_closure;
        if (parallel_closure) *admitted_workers = command - '0';
        return 0;
    }
}

static int tbplan_write(const char *source, const char *input, const char *directory,
                         bool static_input, size_t batch_size, size_t work_budget,
                         const char *config_path, const StaticPlanInput *generated,
                         char *error, size_t error_size)
{
    if (!batch_size || batch_size > LAT_AOT_V2_TBSET_RECORD_LIMIT || !work_budget)
        return fail(error, error_size, "invalid plan budget");
    const char *mode = g_getenv("LATC_WRITE_PLAN_CFG");
    if (mode && strcmp(mode, "0") && strcmp(mode, "1"))
        return fail(error, error_size, "invalid LATC_WRITE_PLAN_CFG");
    bool write_cfg = mode && !strcmp(mode, "1");
    bool exact_static = static_input &&
        g_strcmp0(g_getenv("LATC_TBSET_SELECTION"), "exact-static") == 0;
    if (write_cfg != (config_path != NULL))
        return fail(error, error_size, "plan CFG output requires a translation configuration");
    if (exact_static && write_cfg)
        return fail(error, error_size, "exact static plan cannot write a base CFG");
    if (generated && (!write_cfg ||
        (generated->raw_output ? generated->timeout_ms <= 0 : !generated->sequence)))
        return fail(error, error_size, "static plan requires a configuration and admission");
    CfgProgram program = {0};
    CfgAnalyzeOptions options = {.resolve_jump_tables = true};
    /* The daemon reserves this job's compiler threads before source planning. */
    if (generated && !generated->raw_output) {
        const char *threads = g_getenv("LATC_AOT_THREADS");
        if (threads && g_ascii_isdigit(*threads)) {
            char *end;
            guint64 count = g_ascii_strtoull(threads, &end, 10);
            if (!*end && count <= G_MAXUINT) options.root_workers = count;
        }
    }
    LatTbKeySet requested = {0};
    uint32_t flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;
    uint8_t digest[32];
    GArray *sets[2] = {g_array_new(FALSE, FALSE, sizeof(LatTbKey)),
                       g_array_new(FALSE, FALSE, sizeof(LatTbKey))};
    GPtrArray *created = g_ptr_array_new_with_free_func(g_free);
    GKeyFile *manifest = g_key_file_new();
    LatFileDigest *sum = lat_file_digest_new();
    LatcTbClosure *closure = NULL;
    char *source_sha = NULL;
    g_autofree char *staging = NULL;
    g_autofree char *input_sha = NULL;
    g_autofree char *artifact_path = NULL;
    const char *output_dir = directory;
    LatcPlanCfgIdentity cfg_identity = {.analysis_options = LATC_PLAN_CFG_JUMP_TABLES};
    LatcPlanCfgInfo cfg_info = {0};
    PlanCfgWriter writer = {0};
    GThread *writer_thread = NULL;
    gint64 artifact_start = 0, writer_start = 0, writer_wait = 0;
    bool allow_parallel_artifact = false;
    unsigned admitted_workers = 0, closure_workers = 0;
    bool made_directory = false;
    bool made_input = false;
    int result = -1;
    gint64 cfg_start = latc_cfg_timing_start(), discovery_us = 0, closure_us = 0;
    if (exact_static) {
        source_sha = file_sha(source, true);
        if (!parse_sha(source_sha, digest)) {
            fail(error, error_size, "cannot hash exact static plan source");
            goto out;
        }
        if (latc_tbset_source_flags(source, &flags, error, error_size) ||
            lat_tb_key_set_read_file_mode(input, digest, NULL, flags, &requested,
                                          error, error_size))
            goto out;
        discovery_us = latc_cfg_timing_elapsed(cfg_start);
        goto write_shards;
    }
    if (generated) {
        source_sha = file_sha(source, true);
        if (!parse_sha(source_sha, cfg_identity.source)) {
            fail(error, error_size, "cannot hash offline plan source");
            goto out;
        }
    }
    if (write_cfg && !generated) {
        input_sha = file_sha(input, false);
        if (!parse_sha(input_sha, cfg_identity.input_tbset)) {
            fail(error, error_size, "cannot hash original plan TB set");
            goto out;
        }
        if (latc_plan_cfg_config_digest(config_path, cfg_identity.translation_config,
                                        error, error_size)) goto out;
    }
    CfgAnalyzeOptions cfg_options = options;
    if (generated && generated->raw_output) cfg_options.root_workers = generated->cfg_workers;
    if (cfg_analyze_elf(source, &cfg_options, &program, error, error_size)) goto out;
    gint64 cfg_us = latc_cfg_timing_elapsed(cfg_start);
    if (generated) {
        if (generated->raw_output) {
            if (offline_plan_wait(generated, source, &program, &allow_parallel_artifact,
                                  &admitted_workers, error, error_size)) goto out;
        } else {
            size_t written;
            if (write_plan_static_tbset(input, source, &program, generated->sequence,
                                        &written, error, error_size)) goto out;
            made_input = true;
        }
        g_autofree char *after = file_sha(source, true);
        if (g_strcmp0(source_sha, after)) {
            fail(error, error_size, "offline plan source changed before release");
            goto out;
        }
        if (latc_plan_cfg_config_digest(config_path, cfg_identity.translation_config,
                                        error, error_size)) goto out;
        if (memcmp(cfg_identity.translation_config, generated->config_digest, 32)) {
            fail(error, error_size, "offline translation configuration changed before release");
            goto out;
        }
        input_sha = file_sha(input, false);
        if (!parse_sha(input_sha, cfg_identity.input_tbset)) {
            fail(error, error_size, "cannot hash canonical offline TB set");
            goto out;
        }
    }
    if (write_cfg) {
        artifact_start = latc_cfg_timing_start();
        if (!source_sha) source_sha = file_sha(source, true);
        if (!parse_sha(source_sha, cfg_identity.source)) {
            fail(error, error_size, "cannot hash plan source");
            goto out;
        }
        if (cfg_start) latc_cfg_timing_report(source_sha, "plan", "full", cfg_us);
        staging = g_strdup_printf("%s.staging.XXXXXX", directory);
        if (!mkdtemp(staging)) {
            fail(error, error_size, "cannot create private plan staging directory");
            goto out;
        }
        made_directory = true;
        output_dir = staging;
        artifact_path = g_build_filename(staging, LATC_PLAN_CFG_NAME, NULL);
        g_ptr_array_add(created, g_strdup(artifact_path));
        writer = (PlanCfgWriter){ .graph = program, .path = artifact_path,
                                 .identity = &cfg_identity, .info = &cfg_info };
        if (allow_parallel_artifact && cfg_writer_has_headroom(program.tb_count)) {
            /* TBSET apply mutates/resizes the TB array; the other tables stay
             * read-only until the writer joins. */
            CfgTb *snapshot = g_try_new(CfgTb, program.tb_count);
            if (snapshot) {
                memcpy(snapshot, program.tbs, program.tb_count * sizeof(*snapshot));
                writer.graph.tbs = snapshot;
                writer_start = latc_cfg_timing_start();
                writer_thread = g_thread_try_new("latc-plan-cfg", write_base_cfg, &writer, NULL);
                if (!writer_thread) {
                    g_free(snapshot);
                    writer.graph.tbs = program.tbs;
                }
            }
        }
        if (!writer_thread) {
            write_base_cfg(&writer);
            if (writer.status) {
                fail(error, error_size, "%s", writer.error);
                goto out;
            }
        }
    }
    gint64 discovery_start = cfg_start ? g_get_monotonic_time() : 0;
    if (latc_tbset_prepare_discovery(input, source, &program, static_input,
                                      digest, error, error_size) ||
        lat_tb_key_set_read_file(input, digest, &requested, error, error_size)) goto out;
    if (generated && (!requested.sequence ||
        (generated->sequence && requested.sequence != generated->sequence))) {
        fail(error, error_size, "offline plan requires a canonical TB set sequence");
        goto out;
    }
    if (!source_sha) source_sha = file_sha(source, true);
    if (!source_sha) { fail(error, error_size, "cannot hash plan source"); goto out; }
    for (unsigned i = 0; i < 32; i++) {
        unsigned byte = (g_ascii_xdigit_value(source_sha[2*i]) << 4) |
                        g_ascii_xdigit_value(source_sha[2*i+1]);
        if (digest[i] != byte) { fail(error, error_size, "plan source identity changed"); goto out; }
    }
    if (cfg_start && !write_cfg) latc_cfg_timing_report(source_sha, "plan", "full", cfg_us);
    ElfFile elf;
    elf_load(source, &elf);
    uint64_t base = UINT64_MAX;
    const Elf64_Phdr *ph = (const void *)(elf.data + elf.eh->e_phoff);
    for (unsigned i = 0; i < elf.eh->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < base) base = ph[i].p_vaddr;
    elf_free(&elf);
    if (base == UINT64_MAX) { fail(error, error_size, "plan source has no load base"); goto out; }
    for (size_t i = 0; i < program.tb_count; i++) {
        const CfgTb *tb = &program.tbs[i];
        if (!tb->selected || !(tb->semantic_flags & CFG_TB_PARALLEL)) continue;
        if (tb->start < base) { fail(error, error_size, "plan key before load base"); goto out; }
        LatTbKey key = {.guest_rva = tb->start - base, .flags = 3};
        g_array_append_val(sets[tb->observed ? 0 : 1], key);
    }
    discovery_us = latc_cfg_timing_elapsed(discovery_start);
    gint64 closure_start = cfg_start ? g_get_monotonic_time() : 0;
    bool parallel_artifact = writer_thread != NULL;
    if (admitted_workers && writer_thread && g_atomic_int_get(&writer.completed)) {
        /* Reclaim the completed writer's slot, but never wait for a live
         * writer just to start an additional closure scanner. */
        finish_base_cfg(&writer_thread, &writer);
        if (writer.status) {
            fail(error, error_size, "%s", writer.error);
            goto out;
        }
    }
    closure_workers = admitted_workers ?
        admitted_workers - (writer_thread != NULL) : options.root_workers;
    closure = latc_tb_closure_new(source, &program, closure_workers,
                                 error, error_size);
    if (!closure) goto out;
    bool done = false;
    while (!done) {
        CfgTb *targets;
        size_t count;
        if (latc_tb_closure_advance(closure, work_budget, batch_size,
            &targets, &count, &done, error, error_size)) goto out;
        if (count > G_MAXUINT - sets[1]->len) {
            g_free(targets);
            fail(error, error_size, "plan candidate collection too large");
            goto out;
        }
        for (size_t i = 0; i < count; i++) {
            if (targets[i].start < base) {
                g_free(targets);
                fail(error, error_size, "plan candidate before load base");
                goto out;
            }
            LatTbKey key = {.guest_rva = targets[i].start - base, .flags = 3};
            g_array_append_val(sets[1], key);
        }
        g_free(targets);
    }
    for (unsigned kind = 0; kind < 2; kind++) unique_keys(sets[kind]);
    size_t supported = sets[1]->len;
    latc_tbset_filter_static_keys(source, base, (LatTbKey *)sets[1]->data, &supported);
    g_array_set_size(sets[1], supported);
    closure_us = latc_cfg_timing_elapsed(closure_start);
    if (writer_thread) {
        gint64 started = latc_cfg_timing_start();
        finish_base_cfg(&writer_thread, &writer);
        writer_wait = latc_cfg_timing_elapsed(started);
        if (writer.status) {
            fail(error, error_size, "%s", writer.error);
            goto out;
        }
    }
    if (artifact_start) {
        fprintf(stderr, "latc: compile timing source=%s plan_cfg_write_ms=%"
                G_GINT64_FORMAT " plan_cfg_bytes=%" G_GUINT64_FORMAT "\n",
                source_sha, writer.elapsed_us / 1000, cfg_info.bytes);
        fprintf(stderr, "latc: plan artifact timing parallel=%d prepare_us=%" G_GINT64_FORMAT
                " wait_us=%" G_GINT64_FORMAT "\n", parallel_artifact,
                parallel_artifact ? writer_start - artifact_start : 0, writer_wait);
    }
write_shards:;
    gint64 write_start = cfg_start ? g_get_monotonic_time() : 0;
    gint64 sync_us = 0;
    gint64 *sync_time = cfg_start ? &sync_us : NULL;
    if (!write_cfg) {
        if (mkdir(output_dir, 0700)) { fail(error, error_size, "cannot create plan directory"); goto out; }
        made_directory = true;
    } else {
        g_autofree char *final_input_sha = file_sha(input, false);
        if (g_strcmp0(input_sha, final_input_sha)) {
            fail(error, error_size, "original plan TB set changed");
            goto out;
        }
    }
    size_t shards = 0;
    uint64_t total = 0;
    for (unsigned kind = 0; kind < 2; kind++) {
        LatTbKey *keys = exact_static ? requested.keys : (LatTbKey *)sets[kind]->data;
        size_t count = exact_static ? (kind ? requested.count : 0) : sets[kind]->len;
        for (size_t i = 0; i < count; i += batch_size) {
            LatTbKeySet part = {.keys = keys + i,
                .count = MIN(batch_size, count - i), .sequence = requested.sequence};
            memcpy(part.source_sha256, digest, 32);
            if (save_shard(output_dir, manifest, shards++, kind, &part, flags, created,
                             sync_time, error, error_size)) goto out;
            for (size_t j = 0; j < part.count; j++) hash_key(sum, kind, &part.keys[j]);
            total += part.count;
        }
    }
    if (!shards) { fail(error, error_size, "empty translation plan"); goto out; }
    g_key_file_set_uint64(manifest, "plan", "version", 3);
    g_key_file_set_boolean(manifest, "plan", "complete", true);
    g_key_file_set_string(manifest, "plan", "source", source_sha);
    g_key_file_set_string(manifest, "plan", "build", LATC_BUILD_ID);
    g_key_file_set_string(manifest, "plan", "identity", lat_file_digest_get_hex(sum));
    g_key_file_set_uint64(manifest, "plan", "shards", shards);
    g_key_file_set_uint64(manifest, "plan", "keys", total);
    if (write_cfg) {
        char header_sha[65], payload_sha[65], config_sha[65];
        format_sha(cfg_info.header_sha, header_sha);
        format_sha(cfg_info.payload_sha, payload_sha);
        format_sha(cfg_identity.translation_config, config_sha);
        g_key_file_set_string(manifest, "base-cfg", "name", LATC_PLAN_CFG_NAME);
        g_key_file_set_string(manifest, "base-cfg", "header-sha256", header_sha);
        g_key_file_set_string(manifest, "base-cfg", "payload-sha256", payload_sha);
        g_key_file_set_string(manifest, "base-cfg", "input-sha256", input_sha);
        g_key_file_set_string(manifest, "base-cfg", "config-sha256", config_sha);
        g_key_file_set_uint64(manifest, "base-cfg", "bytes", cfg_info.bytes);
    }
    char *path = g_build_filename(output_dir, "plan.ini", NULL);
    gsize length;
    char *data = g_key_file_to_data(manifest, &length, NULL);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) g_ptr_array_add(created, g_strdup(path));
    if (fd < 0 || write(fd, data, length) != (ssize_t)length ||
        fchmod(fd, 0400) || plan_fsync(fd, sync_time))
        fail(error, error_size, "cannot commit translation plan");
    else result = 0;
    if (fd >= 0 && close(fd) && !result) result = fail(error, error_size, "cannot close plan");
    g_free(path);
    g_free(data);
    if (!result) {
        fd = open(output_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0 || plan_fsync(fd, sync_time))
            result = fail(error, error_size, "cannot synchronize plan directory");
        if (fd >= 0) close(fd);
    }
    if (!result && write_cfg &&
        syscall(SYS_renameat2, AT_FDCWD, staging, AT_FDCWD, directory, RENAME_NOREPLACE)) {
        result = fail(error, error_size, "cannot publish base CFG plan without replacing an existing plan");
    }
    if (!result && cfg_start) {
        gint64 write_us = latc_cfg_timing_elapsed(write_start) - sync_us;
        fprintf(stderr, "latc: compile timing source=%s"
                " plan_discovery_ms=%" G_GINT64_FORMAT
                " plan_closure_ms=%" G_GINT64_FORMAT
                " plan_shard_write_ms=%" G_GINT64_FORMAT
                " plan_sync_ms=%" G_GINT64_FORMAT " plan_closure_workers=%u plan_workers_admitted=%u\n",
                source_sha, discovery_us / 1000, closure_us / 1000,
                write_us / 1000, sync_us / 1000, closure_workers, admitted_workers);
    }
    if (!result) fprintf(stderr,
        "latc: discovery plan complete required=%u static=%zu shards=%zu frontier=0\n",
        sets[0]->len, exact_static ? requested.count : (size_t)sets[1]->len, shards);
out:
    finish_base_cfg(&writer_thread, &writer);
    if (result) {
        if (made_input) unlink(input);
        for (guint i = 0; i < created->len; i++) unlink(g_ptr_array_index(created, i));
        if (made_directory) rmdir(output_dir);
    }
    g_free(source_sha);
    latc_tb_closure_free(closure);
    lat_tb_key_set_destroy(&requested);
    cfg_program_destroy(&program);
    g_array_free(sets[0], TRUE);
    g_array_free(sets[1], TRUE);
    g_ptr_array_free(created, TRUE);
    g_key_file_free(manifest);
    lat_file_digest_free(sum);
    return result;
}

int latc_tbplan_write(const char *source, const char *input, const char *directory,
                       bool static_input, size_t batch_size, size_t work_budget,
                       const char *config_path, char *error, size_t error_size)
{
    return tbplan_write(source, input, directory, static_input, batch_size,
                         work_budget, config_path, NULL, error, error_size);
}

int latc_tbplan_write_offline(const char *source, const char *input,
                               const char *directory, const char *raw_output,
                               size_t batch_size, size_t work_budget,
                               const char *config_path, const uint8_t config_digest[32],
                               int timeout_ms, unsigned cfg_workers,
                               char *error, size_t error_size)
{
    StaticPlanInput gate = {
        .raw_output = raw_output, .config_digest = config_digest, .timeout_ms = timeout_ms,
        .cfg_workers = cfg_workers,
    };
    return tbplan_write(source, input, directory, false, batch_size,
                         work_budget, config_path, &gate, error, error_size);
}

int latc_tbplan_write_source(const char *source, const char *input,
                            const char *directory, size_t batch_size,
                            size_t work_budget, const char *config_path,
                            const uint8_t config_digest[32], uint64_t sequence,
                            char *error, size_t error_size)
{
    StaticPlanInput admitted = {.config_digest = config_digest, .sequence = sequence};
    return tbplan_write(source, input, directory, false, batch_size,
                         work_budget, config_path, &admitted, error, error_size);
}

static bool private_file(const char *path)
{
    struct stat status;
    return !lstat(path, &status) && S_ISREG(status.st_mode) &&
        status.st_uid == getuid() && status.st_nlink == 1 &&
        (status.st_mode & 0777) == 0400;
}

static bool private_directory(const char *path)
{
    struct stat status;
    return !lstat(path, &status) && S_ISDIR(status.st_mode) &&
        status.st_uid == getuid() && (status.st_mode & 0777) == 0700;
}

int latc_tbplan_load_base_cfg(const char *source,
                              const char *directory, const char *config_path,
                              CfgProgram *program, uint8_t digest[32],
                              uint8_t tbset_digest[32],
                              char *error, size_t error_size)
{
    g_autoptr(GKeyFile) manifest = g_key_file_new();
    g_autofree char *path = g_build_filename(directory, "plan.ini", NULL);
    if (!private_directory(directory) || !private_file(path) ||
        !g_key_file_load_from_file(manifest, path, G_KEY_FILE_NONE, NULL) ||
        g_key_file_get_uint64(manifest, "plan", "version", NULL) != 3 ||
        !g_key_file_get_boolean(manifest, "plan", "complete", NULL)) {
        return fail(error, error_size, "missing or invalid private plan manifest");
    }
    g_autofree char *build = g_key_file_get_string(manifest, "plan", "build", NULL);
    g_autofree char *guest = g_key_file_get_string(manifest, "plan", "source", NULL);
    g_autofree char *name = g_key_file_get_string(manifest, "base-cfg", "name", NULL);
    g_autofree char *header = g_key_file_get_string(manifest, "base-cfg", "header-sha256", NULL);
    g_autofree char *payload = g_key_file_get_string(manifest, "base-cfg", "payload-sha256", NULL);
    g_autofree char *tbset = g_key_file_get_string(manifest, "base-cfg", "input-sha256", NULL);
    g_autofree char *config = g_key_file_get_string(manifest, "base-cfg", "config-sha256", NULL);
    LatcPlanCfgIdentity identity = {.analysis_options = LATC_PLAN_CFG_JUMP_TABLES};
    LatcPlanCfgInfo info = {.bytes = g_key_file_get_uint64(manifest, "base-cfg", "bytes", NULL)};
    if (g_strcmp0(build, LATC_BUILD_ID) || g_strcmp0(name, LATC_PLAN_CFG_NAME) ||
        !info.bytes || !parse_sha(header, info.header_sha) ||
        !parse_sha(payload, info.payload_sha) || !parse_sha(tbset, identity.input_tbset)) {
        return fail(error, error_size, "base CFG artifact missing or manifest identity invalid");
    }
    g_autofree char *actual_source = file_sha(source, true);
    if (!parse_sha(actual_source, identity.source) || g_strcmp0(guest, actual_source)) {
        return fail(error, error_size, "base CFG artifact source digest mismatch");
    }
    uint8_t config_digest[32];
    if (latc_plan_cfg_config_digest(config_path, identity.translation_config,
                                    error, error_size)) return -1;
    if (!parse_sha(config, config_digest) ||
        memcmp(config_digest, identity.translation_config, 32)) {
        return fail(error, error_size, "base CFG artifact translation configuration mismatch");
    }
    g_autofree char *artifact = g_build_filename(directory, name, NULL);
    if (latc_plan_cfg_read(artifact, &identity, &info, program, error, error_size)) return -1;
    memcpy(digest, identity.source, 32);
    memcpy(tbset_digest, identity.input_tbset, 32);
    return 0;
}

static int inspect_plan(const char *source, const char *directory, const char *module,
                      int module_fd,
                      char *error, size_t error_size)
{
    if (!private_directory(directory))
        return fail(error, error_size, "invalid private plan directory");
    GKeyFile *manifest = g_key_file_new();
    char *path = g_build_filename(directory, "plan.ini", NULL);
    int result = -1;
    char *actual_source = file_sha(source, true), *recorded_source = NULL, *build = NULL, *identity = NULL;
    GString *listing = g_string_new(NULL);
    LatFileDigest *sum = lat_file_digest_new();
    if (!private_file(path) || !g_key_file_load_from_file(manifest, path, G_KEY_FILE_NONE, NULL)) goto out;
    recorded_source = g_key_file_get_string(manifest, "plan", "source", NULL);
    build = g_key_file_get_string(manifest, "plan", "build", NULL);
    identity = g_key_file_get_string(manifest, "plan", "identity", NULL);
    uint64_t shards = g_key_file_get_uint64(manifest, "plan", "shards", NULL);
    if (!actual_source || !recorded_source || strcmp(actual_source, recorded_source) ||
        !build || strcmp(build, LATC_BUILD_ID) || !identity ||
        g_key_file_get_uint64(manifest, "plan", "version", NULL) != 3 ||
        !g_key_file_get_boolean(manifest, "plan", "complete", NULL) ||
        !shards || shards > G_MAXUINT) goto out;
    uint8_t digest[32];
    uint32_t flags;
    if (strlen(actual_source) != 64 ||
        latc_tbset_source_flags(source, &flags, error, error_size)) goto out;
    for (unsigned i = 0; i < 32; i++) digest[i] =
        (g_ascii_xdigit_value(actual_source[2*i]) << 4) | g_ascii_xdigit_value(actual_source[2*i+1]);
    uint64_t total = 0;
    unsigned previous_kind = 0;
    LatTbKey previous = {0};
    bool have_previous = false;
    for (uint64_t i = 0; i < shards; i++) {
        char *group = g_strdup_printf("shard%" G_GUINT64_FORMAT, i);
        char *name = g_key_file_get_string(manifest, group, "name", NULL);
        char *mode = g_key_file_get_string(manifest, group, "mode", NULL);
        char *sha = g_key_file_get_string(manifest, group, "sha256", NULL);
        uint64_t count = g_key_file_get_uint64(manifest, group, "keys", NULL);
        unsigned kind = mode && !strcmp(mode, "exact-static");
        char *expected = g_strdup_printf("%s-%08" G_GUINT64_FORMAT ".tbset",
                                          kind ? "static" : "required", i);
        char *shard_path = g_build_filename(directory, expected, NULL);
        char *actual_sha = file_sha(shard_path, false);
        LatTbKeySet keys = {0};
        bool valid = name && !strcmp(name, expected) && mode &&
            (kind || !strcmp(mode, "exact")) && sha && actual_sha && !strcmp(sha, actual_sha) &&
            count && count <= LAT_AOT_V2_TBSET_RECORD_LIMIT && private_file(shard_path) &&
            !lat_tb_key_set_read_file_mode(shard_path, digest, NULL, flags, &keys,
                                           error, error_size) &&
            count == keys.count && kind >= previous_kind;
        for (size_t j = 0; valid && j < keys.count; j++) {
            if (have_previous && kind == previous_kind && compare_key(&previous, &keys.keys[j]) >= 0)
                valid = false;
            previous = keys.keys[j];
            previous_kind = kind;
            have_previous = true;
            hash_key(sum, kind, &keys.keys[j]);
        }
        if (valid && module_fd >= 0 && lat_aot_v2_module_validate_tbset_fd(
                module_fd, shard_path, error, error_size)) valid = false;
        if (valid && module && lat_aot_v2_module_validate_tbset_file(
                module, shard_path, error, error_size)) valid = false;
        if (valid) {
            total += keys.count;
            g_string_append_printf(listing, "%s %s\n", mode, name);
        }
        lat_tb_key_set_destroy(&keys);
        g_free(actual_sha); g_free(shard_path); g_free(expected);
        g_free(sha); g_free(mode); g_free(name); g_free(group);
        if (!valid) goto out;
    }
    if (total != g_key_file_get_uint64(manifest, "plan", "keys", NULL) ||
        strcmp(identity, lat_file_digest_get_hex(sum))) goto out;
    if (!module && module_fd < 0 &&
        fwrite(listing->str, 1, listing->len, stdout) != listing->len) goto out;
    result = 0;
out:
    if (result && error && error_size) fail(error, error_size, "invalid or incomplete translation plan");
    g_free(path); g_free(actual_source); g_free(recorded_source); g_free(build); g_free(identity);
    g_key_file_free(manifest); g_string_free(listing, TRUE); lat_file_digest_free(sum);
    return result;
}

int latc_tbplan_list_offline(const char *source, const char *input,
                              const char *directory, const char *config_path,
                              char *error, size_t error_size)
{
    g_autoptr(GKeyFile) manifest = g_key_file_new();
    g_autofree char *path = g_build_filename(directory, "plan.ini", NULL);
    if (!private_directory(directory) || !private_file(path) ||
        !g_key_file_load_from_file(manifest, path, G_KEY_FILE_NONE, NULL)) {
        return fail(error, error_size, "invalid private offline plan");
    }
    g_autofree char *expected_input = g_key_file_get_string(manifest, "base-cfg", "input-sha256", NULL);
    g_autofree char *expected_config = g_key_file_get_string(manifest, "base-cfg", "config-sha256", NULL);
    g_autofree char *actual_input = file_sha(input, false);
    uint8_t config[32];
    char config_hex[65];
    if (latc_plan_cfg_config_digest(config_path, config, error, error_size)) return -1;
    format_sha(config, config_hex);
    if (!actual_input || g_strcmp0(actual_input, expected_input) ||
        g_strcmp0(config_hex, expected_config)) {
        return fail(error, error_size, "offline plan TBSET or configuration identity mismatch");
    }
    return latc_tbplan_list(source, directory, error, error_size);
}

int latc_tbplan_list(const char *source, const char *directory,
                      char *error, size_t error_size)
{
    return inspect_plan(source, directory, NULL, -1, error, error_size);
}

int latc_tbplan_validate_module(const char *source, const char *directory,
                                 const char *module, char *error, size_t error_size)
{
    return inspect_plan(source, directory, module, -1, error, error_size);
}

int latc_tbplan_validate_module_fd(const char *source, const char *directory,
                                   int module_fd, char *error, size_t error_size)
{
    g_return_val_if_fail(module_fd >= 0, -1);
    return inspect_plan(source, directory, NULL, module_fd, error, error_size);
}
