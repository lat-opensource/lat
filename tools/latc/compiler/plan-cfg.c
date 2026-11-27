#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "plan-cfg.h"
#include "latc-build-id.h"
#include "lat-translation-config.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Version 2: fixed little-endian header, then tables in this order. */
enum {
    CFG_VERSION = 4, CFG_HEADER_BYTES = 304,
    CFG_FUNCTION_BYTES = 48, CFG_TB_BYTES = 48, CFG_EDGE_BYTES = 24,
    CFG_RANGE_BYTES = 16, CFG_INBOUND_BYTES = 16,
    CFG_OPTIONS = 16, CFG_PAYLOAD_BYTES = 24, CFG_COUNTS = 32,
    CFG_SOURCE = 112, CFG_TBSET = 144, CFG_CONFIG = 176,
    CFG_BUILD = 208, CFG_PAYLOAD_SHA = 272,
};

enum {
    FUNCTIONS, TBS, EDGES, RANGES, INBOUND, OPEN_FUNCTIONS, ERROR_FUNCTIONS,
    JUMP_TABLES, JUMP_TARGETS, NAMES, COUNT_FIELDS,
};

#define CFG_SIZE_LIMIT (UINT64_C(2) << 30)

static const uint8_t cfg_magic[8] = "LATPCFG";

static int fail(char *error, size_t size, const char *message)
{
    if (error && size) snprintf(error, size, "%s", message);
    return -1;
}

int latc_read_translation_config(const char *path, LatTranslationConfig *config,
                                 char *error, size_t error_size)
{
    uint8_t data[LAT_TRANSLATION_CONFIG_HEADER_SIZE +
        8 * (LAT_CONFIG_FIELD_COUNT + LAT_TRANSLATION_CONFIG_FEATURE_LIMIT)];
    struct stat st;
    LatTranslationConfig build;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size < LAT_TRANSLATION_CONFIG_HEADER_SIZE ||
        (uint64_t)st.st_size > sizeof(data) ||
        pread(fd, data, st.st_size, 0) != st.st_size) {
        if (fd >= 0) close(fd);
        return fail(error, error_size, "cannot read plan translation configuration");
    }
    close(fd);
    if (lat_translation_config_init(&build, LATC_BUILD_ID, LAT_CONFIG_ABI_X86_64,
                                     1, error, error_size) ||
        lat_translation_config_decode(data, st.st_size, build.build_id,
                                       config, error, error_size)) return -1;
    if (config->guest_abi != LAT_CONFIG_ABI_X86_64 || config->native_replay_domain) {
        return fail(error, error_size, "plan configuration requires export-worker snapshot");
    }
    return 0;
}

int latc_plan_cfg_config_digest(const char *path, uint8_t digest[32],
                                char *error, size_t error_size)
{
    LatTranslationConfig config;
    if (latc_read_translation_config(path, &config, error, error_size)) return -1;
    return lat_translation_config_digest(&config, digest, error, error_size);
}
static void put32(uint8_t *dst, uint32_t value)
{
    value = GUINT32_TO_LE(value);
    memcpy(dst, &value, sizeof(value));
}

static void put64(uint8_t *dst, uint64_t value)
{
    value = GUINT64_TO_LE(value);
    memcpy(dst, &value, sizeof(value));
}

static uint32_t get32(const uint8_t *src)
{
    uint32_t value;
    memcpy(&value, src, sizeof(value));
    return GUINT32_FROM_LE(value);
}

static uint64_t get64(const uint8_t *src)
{
    uint64_t value;
    memcpy(&value, src, sizeof(value));
    return GUINT64_FROM_LE(value);
}

static void hash_bytes(const void *data, size_t bytes, uint8_t digest[32])
{
    LatFileDigest *sha = lat_file_digest_new();
    gsize length = 32;
    lat_file_digest_update(sha, data, bytes);
    lat_file_digest_get(sha, digest, &length);
    lat_file_digest_free(sha);
}

static bool payload_size(const uint64_t count[COUNT_FIELDS], uint64_t *size)
{
    static const size_t width[] = {CFG_FUNCTION_BYTES, CFG_TB_BYTES,
                                    CFG_EDGE_BYTES, CFG_RANGE_BYTES,
                                    CFG_INBOUND_BYTES};
    if (count[NAMES] > CFG_SIZE_LIMIT - CFG_HEADER_BYTES ||
        count[OPEN_FUNCTIONS] > count[FUNCTIONS] ||
        count[ERROR_FUNCTIONS] > count[FUNCTIONS] - count[OPEN_FUNCTIONS]) {
        return false;
    }
    uint64_t total = count[NAMES];
    for (size_t i = 0; i < G_N_ELEMENTS(width); i++) {
        if (count[i] > (CFG_SIZE_LIMIT - CFG_HEADER_BYTES - total) / width[i]) {
            return false;
        }
        total += count[i] * width[i];
    }
    for (size_t i = 0; i < COUNT_FIELDS; i++) {
        if (count[i] > SIZE_MAX) return false;
    }
    *size = total;
    return true;
}

static int write_record(FILE *file, LatFileDigest *sha, const void *record, size_t n)
{
    if (fwrite(record, 1, n, file) != n) return -1;
    lat_file_digest_update(sha, record, n);
    return 0;
}

static int write_tables(FILE *file, LatFileDigest *sha, const CfgProgram *cfg)
{
    uint8_t data[CFG_FUNCTION_BYTES];
    uint64_t name_offset = 0;
    for (size_t i = 0; i < cfg->function_count; i++) {
        const CfgProgramFunction *fn = &cfg->functions[i];
        uint32_t name_size = strlen(fn->name) + 1;
        put64(data, fn->start);
        put64(data + 8, fn->size);
        put64(data + 16, fn->first_tb);
        put64(data + 24, fn->tb_count);
        put64(data + 32, name_offset);
        put32(data + 40, fn->status);
        put32(data + 44, name_size);
        if (write_record(file, sha, data, CFG_FUNCTION_BYTES)) return -1;
        name_offset += name_size;
    }
    for (size_t i = 0; i < cfg->tb_count; i++) {
        const CfgTb *tb = &cfg->tbs[i];
        put64(data, tb->start);
        put64(data + 8, tb->end);
        put64(data + 16, tb->terminator_pc);
        put64(data + 24, tb->first_edge);
        put64(data + 32, tb->edge_count);
        put32(data + 40, tb->semantic_flags);
        put32(data + 44, tb->terminator | (tb->selected << 8) |
              (tb->observed << 9) | (tb->noreturn_call << 10));
        if (write_record(file, sha, data, CFG_TB_BYTES)) return -1;
    }
    for (size_t i = 0; i < cfg->edge_count; i++) {
        const CfgProgramEdge *edge = &cfg->edges[i];
        put64(data, edge->from);
        put64(data + 8, edge->to);
        put32(data + 16, edge->kind);
        put32(data + 20, edge->resolution);
        if (write_record(file, sha, data, CFG_EDGE_BYTES)) return -1;
    }
    for (size_t i = 0; i < cfg->exec_range_count; i++) {
        const CfgExecRange *range = &cfg->exec_ranges[i];
        put64(data, range->start);
        put64(data + 8, range->size);
        if (write_record(file, sha, data, CFG_RANGE_BYTES)) return -1;
    }
    for (size_t i = 0; i < cfg->inbound_count; i++) {
        put64(data, cfg->inbound[i].source);
        put64(data + 8, cfg->inbound[i].target);
        if (write_record(file, sha, data, CFG_INBOUND_BYTES)) return -1;
    }
    for (size_t i = 0; i < cfg->function_count; i++) {
        const char *name = cfg->functions[i].name;
        if (write_record(file, sha, name, strlen(name) + 1)) return -1;
    }
    return 0;
}

int latc_plan_cfg_write(const char *path, const LatcPlanCfgIdentity *identity,
                         const CfgProgram *program, LatcPlanCfgInfo *info,
                         char *error, size_t error_size)
{
    uint8_t header[CFG_HEADER_BYTES] = {0};
    uint64_t counts[COUNT_FIELDS] = {
        program->function_count, program->tb_count, program->edge_count,
        program->exec_range_count, program->inbound_count,
        program->open_function_count, program->error_function_count,
        program->resolved_jump_tables, program->resolved_jump_table_targets, 0,
    };
    uint64_t size;
    for (size_t i = 0; i < program->function_count; i++) {
        size_t n = strlen(program->functions[i].name) + 1;
        if (n > UINT32_MAX || n > CFG_SIZE_LIMIT - counts[NAMES]) {
            return fail(error, error_size, "invalid base CFG function name size");
        }
        counts[NAMES] += n;
    }
    if (!payload_size(counts, &size) ||
        (identity->analysis_options & ~LATC_PLAN_CFG_JUMP_TABLES)) {
        return fail(error, error_size, "invalid base CFG size or options");
    }
    memcpy(header, cfg_magic, sizeof(cfg_magic));
    put32(header + 8, CFG_VERSION);
    put32(header + 12, sizeof(header));
    put32(header + CFG_OPTIONS, identity->analysis_options);
    put64(header + CFG_PAYLOAD_BYTES, size);
    for (size_t i = 0; i < COUNT_FIELDS; i++) put64(header + CFG_COUNTS + 8 * i, counts[i]);
    memcpy(header + CFG_SOURCE, identity->source, 32);
    memcpy(header + CFG_TBSET, identity->input_tbset, 32);
    memcpy(header + CFG_CONFIG, identity->translation_config, 32);
    memcpy(header + CFG_BUILD, LATC_BUILD_ID, 64);
    int fd = open(path, O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_WRONLY, 0600);
    if (fd < 0) return fail(error, error_size, "cannot create base CFG artifact");
    FILE *file = fdopen(fd, "wb");
    LatFileDigest *sha = lat_file_digest_new();
    int result = -1;
    if (file && fwrite(header, 1, sizeof(header), file) == sizeof(header) &&
        !write_tables(file, sha, program)) {
        gsize len = sizeof(info->payload_sha);
        lat_file_digest_get(sha, header + CFG_PAYLOAD_SHA, &len);
        if (!fseeko(file, 0, SEEK_SET) &&
            fwrite(header, 1, sizeof(header), file) == sizeof(header) &&
            !fflush(file) && !fchmod(fd, 0400) && !fsync(fd)) {
            memcpy(info->payload_sha, header + CFG_PAYLOAD_SHA, len);
            hash_bytes(header, sizeof(header), info->header_sha);
            info->bytes = sizeof(header) + size;
            result = 0;
        }
    }
    if ((file ? fclose(file) : close(fd)) || result) {
        unlink(path);
        result = fail(error, error_size, "cannot write or sync base CFG artifact");
    }
    lat_file_digest_free(sha);
    return result;
}

static bool bounded_span(uint64_t first, uint64_t count, uint64_t total)
{
    return first <= total && count <= total - first;
}

static bool read_tables(const uint8_t *data, const uint64_t count[COUNT_FIELDS],
                         CfgProgram *cfg)
{
    const uint8_t *names = data + count[FUNCTIONS] * CFG_FUNCTION_BYTES +
        count[TBS] * CFG_TB_BYTES + count[EDGES] * CFG_EDGE_BYTES +
        count[RANGES] * CFG_RANGE_BYTES + count[INBOUND] * CFG_INBOUND_BYTES;
    uint64_t name_offset = 0;

    cfg->functions = calloc(count[FUNCTIONS], sizeof(*cfg->functions));
    cfg->tbs = calloc(count[TBS], sizeof(*cfg->tbs));
    cfg->edges = calloc(count[EDGES], sizeof(*cfg->edges));
    cfg->exec_ranges = calloc(count[RANGES], sizeof(*cfg->exec_ranges));
    cfg->inbound = calloc(count[INBOUND], sizeof(*cfg->inbound));
    if ((count[FUNCTIONS] && !cfg->functions) || (count[TBS] && !cfg->tbs) ||
        (count[EDGES] && !cfg->edges) || (count[RANGES] && !cfg->exec_ranges) ||
        (count[INBOUND] && !cfg->inbound)) return false;

    size_t open_count = 0, error_count = 0;
    for (size_t i = 0; i < count[FUNCTIONS]; i++, data += CFG_FUNCTION_BYTES) {
        uint64_t first = get64(data + 16), n = get64(data + 24);
        uint32_t status = get32(data + 40), name_size = get32(data + 44);
        uint64_t start = get64(data), size = get64(data + 8);
        if (!bounded_span(first, n, count[TBS]) || status > CFG_FUNCTION_ERROR ||
            size > UINT64_MAX - start || get64(data + 32) != name_offset ||
            !name_size || !bounded_span(name_offset, name_size, count[NAMES]) ||
            names[name_offset + name_size - 1] ||
            memchr(names + name_offset, 0, name_size - 1)) return false;
        char *name = strdup((const char *)names + name_offset);
        if (!name) return false;
        cfg->functions[cfg->function_count++] = (CfgProgramFunction) {
            .name = name, .start = start, .size = size, .status = status,
            .first_tb = first, .tb_count = n,
        };
        open_count += status == CFG_FUNCTION_OPEN;
        error_count += status == CFG_FUNCTION_ERROR;
        name_offset += name_size;
    }
    if (name_offset != count[NAMES] || open_count != count[OPEN_FUNCTIONS] ||
        error_count != count[ERROR_FUNCTIONS]) return false;
    for (size_t i = 0; i < count[TBS]; i++, data += CFG_TB_BYTES) {
        uint64_t start = get64(data), end = get64(data + 8), terminal = get64(data + 16);
        uint64_t first = get64(data + 24), n = get64(data + 32);
        uint32_t semantic = get32(data + 40), state = get32(data + 44);
        if (!bounded_span(first, n, count[EDGES]) || start >= end ||
            terminal < start || terminal >= end || (state & 0xff) > CFG_TB_STOP ||
            (state & ~0x7ffu) ||
            ((state & 0x400) && (state & 0xff) != CFG_TB_CALL) ||
            (semantic & ~(CFG_TB_CODE64 | CFG_TB_PARALLEL | CFG_TB_BOUNDED))) return false;
        cfg->tbs[i] = (CfgTb) {
            .start = start, .end = end, .terminator_pc = terminal,
            .terminator = state & 0xff, .semantic_flags = semantic,
            .selected = !!(state & 0x100), .observed = !!(state & 0x200),
            .noreturn_call = !!(state & 0x400),
            .first_edge = first, .edge_count = n,
        };
    }
    for (size_t i = 0; i < count[EDGES]; i++, data += CFG_EDGE_BYTES) {
        uint32_t kind = get32(data + 16), resolution = get32(data + 20);
        if (kind > CFG_EDGE_RUNTIME || resolution > CFG_EDGE_RUNTIME_RESOLVED) return false;
        cfg->edges[i] = (CfgProgramEdge) {get64(data), get64(data + 8), kind, resolution};
    }
    size_t consumed_edges = 0;
    for (size_t i = 0; i < count[TBS]; i++) {
        const CfgTb *tb = &cfg->tbs[i];
        if (!tb->edge_count) continue;
        if (tb->first_edge != consumed_edges) return false;
        for (size_t j = 0; j < tb->edge_count; j++, consumed_edges++) {
            if (cfg->edges[consumed_edges].from != tb->start) return false;
        }
    }
    if (consumed_edges != count[EDGES]) return false;
    for (size_t i = 0; i < count[RANGES]; i++, data += CFG_RANGE_BYTES) {
        uint64_t start = get64(data), size = get64(data + 8);
        if (!size || size > UINT64_MAX - start) return false;
        cfg->exec_ranges[i] = (CfgExecRange) {start, size};
    }
    for (size_t i = 0; i < count[INBOUND]; i++, data += CFG_INBOUND_BYTES) {
        IjmpInbound edge = {get64(data), get64(data + 8)};
        if (i) {
            const IjmpInbound *prev = &cfg->inbound[i - 1];
            if (edge.target < prev->target ||
                (edge.target == prev->target && edge.source <= prev->source)) return false;
        }
        cfg->inbound[i] = edge;
    }
    cfg->tb_count = count[TBS];
    cfg->edge_count = count[EDGES];
    cfg->exec_range_count = count[RANGES];
    cfg->inbound_count = count[INBOUND];
    cfg->open_function_count = open_count;
    cfg->error_function_count = error_count;
    cfg->resolved_jump_tables = count[JUMP_TABLES];
    cfg->resolved_jump_table_targets = count[JUMP_TARGETS];
    return true;
}

int latc_plan_cfg_read(const char *path, const LatcPlanCfgIdentity *identity,
                        const LatcPlanCfgInfo *expected, CfgProgram *program,
                        char *error, size_t error_size)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    memset(program, 0, sizeof(*program));
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0777) != 0400 ||
        st.st_size < CFG_HEADER_BYTES || (uint64_t)st.st_size > CFG_SIZE_LIMIT ||
        (expected && (uint64_t)st.st_size != expected->bytes)) {
        if (fd >= 0) close(fd);
        return fail(error, error_size, "invalid private base CFG artifact file");
    }
    GMappedFile *file = g_mapped_file_new_from_fd(fd, FALSE, NULL);
    close(fd);
    if (!file) return fail(error, error_size, "cannot map base CFG artifact");
    const uint8_t *header = (const void *)g_mapped_file_get_contents(file);
    uint64_t counts[COUNT_FIELDS], bytes;
    uint8_t digest[32];
    int result = -1;
    if (g_mapped_file_get_length(file) != (size_t)st.st_size ||
        memcmp(header, cfg_magic, sizeof(cfg_magic)) || get32(header + 8) != CFG_VERSION ||
        get32(header + 12) != CFG_HEADER_BYTES || get32(header + 20) ||
        (get32(header + CFG_OPTIONS) & ~LATC_PLAN_CFG_JUMP_TABLES) ||
        get32(header + CFG_OPTIONS) != identity->analysis_options ||
        memcmp(header + CFG_BUILD, LATC_BUILD_ID, 64) ||
        memcmp(header + CFG_SOURCE, identity->source, 32) ||
        memcmp(header + CFG_TBSET, identity->input_tbset, 32) ||
        memcmp(header + CFG_CONFIG, identity->translation_config, 32)) {
        fail(error, error_size, "base CFG artifact identity or version mismatch");
        goto out;
    }
    if (expected) {
        hash_bytes(header, CFG_HEADER_BYTES, digest);
        if (memcmp(digest, expected->header_sha, sizeof(digest))) {
            fail(error, error_size, "base CFG artifact header digest mismatch");
            goto out;
        }
    }
    for (size_t i = 0; i < COUNT_FIELDS; i++) counts[i] = get64(header + CFG_COUNTS + 8 * i);
    if (!payload_size(counts, &bytes) || bytes != get64(header + CFG_PAYLOAD_BYTES) ||
        bytes != (uint64_t)st.st_size - CFG_HEADER_BYTES) {
        fail(error, error_size, "invalid base CFG artifact bounds");
        goto out;
    }
    const uint8_t *payload = header + CFG_HEADER_BYTES;
    hash_bytes(payload, bytes, digest);
    if (memcmp(digest, header + CFG_PAYLOAD_SHA, sizeof(digest)) ||
        (expected && memcmp(digest, expected->payload_sha, sizeof(digest)))) {
        fail(error, error_size, "base CFG artifact payload digest mismatch");
        goto out;
    }
    if (!read_tables(payload, counts, program)) {
        fail(error, error_size, "invalid base CFG artifact graph records");
        cfg_program_destroy(program);
        goto out;
    }
    result = 0;
out:
    g_mapped_file_unref(file);
    return result;
}
