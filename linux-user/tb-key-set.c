#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "lat-tb-key-set.h"
#include "lat-aot-v2.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TB_KEY_FILE_RECORDS_MAX \
    (((size_t)G_MAXSSIZE - sizeof(LatTbKeyFileHeader)) / sizeof(LatTbKey))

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

static int key_compare(const void *left, const void *right)
{
    const LatTbKey *a = left;
    const LatTbKey *b = right;
    if (a->guest_rva != b->guest_rva) {
        return a->guest_rva < b->guest_rva ? -1 : 1;
    }
    return a->flags < b->flags ? -1 : a->flags > b->flags;
}

static const uint32_t code64_flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;

static bool key_mode_valid(uint32_t flags)
{
    return flags == code64_flags || flags == LAT_AOT_TB_PARALLEL;
}

static int key_valid(const LatTbKey *key, uint32_t flags)
{
    return !key->reserved && key->flags == flags;
}

void lat_tb_key_set_destroy(LatTbKeySet *set)
{
    if (!set) {
        return;
    }
    free(set->keys);
    memset(set, 0, sizeof(*set));
}

static int sort_unique(LatTbKeySet *set, uint32_t flags,
                       char *error, size_t error_size)
{
    if (!set || (set->count && !set->keys) ||
        set->count > TB_KEY_FILE_RECORDS_MAX) {
        errno = EINVAL;
        return fail(error, error_size, "invalid TB key set");
    }
    bool ordered = true;
    for (size_t i = 0; i < set->count; i++) {
        if (!key_valid(&set->keys[i], flags)) {
            errno = EINVAL;
            return fail(error, error_size, "TB key %zu is invalid", i);
        }
        if (i && key_compare(&set->keys[i - 1], &set->keys[i]) >= 0) {
            ordered = false;
        }
    }
    if (ordered) {
        return 0;
    }
    qsort(set->keys, set->count, sizeof(*set->keys), key_compare);
    size_t output = 0;
    for (size_t i = 0; i < set->count; i++) {
        if (!output || key_compare(&set->keys[output - 1],
                                   &set->keys[i])) {
            set->keys[output++] = set->keys[i];
        }
    }
    set->count = output;
    return 0;
}

int lat_tb_key_set_sort_unique(LatTbKeySet *set,
                               char *error, size_t error_size)
{
    return sort_unique(set, code64_flags, error, error_size);
}

int lat_tb_key_set_sort_unique_mode(LatTbKeySet *set, uint32_t flags,
                                    char *error, size_t error_size)
{
    if (!key_mode_valid(flags)) {
        errno = EINVAL;
        return fail(error, error_size, "invalid TB key mode");
    }
    return sort_unique(set, flags, error, error_size);
}

static int read_all_at(int fd, void *data, size_t size, off_t offset)
{
    unsigned char *cursor = data;
    while (size) {
        ssize_t n = pread(fd, cursor, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        cursor += n;
        size -= n;
        offset += n;
    }
    return 0;
}

static int read_fd(int fd, size_t max_records, const uint8_t expected_source[32],
                   const uint8_t expected_sha256[32], uint32_t flags,
                   LatTbKeySet *set,
                   void *config, size_t capacity, size_t *config_size,
                   char *error, size_t error_size)
{
    if (fd < 0 || !set) {
        errno = EINVAL;
        return fail(error, error_size, "invalid TB key set arguments");
    }
    memset(set, 0, sizeof(*set));
    struct stat status;
    LatTbKeyFileHeader header;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_size < (off_t)sizeof(header) ||
        pread(fd, &header, sizeof(header), 0) != (ssize_t)sizeof(header)) {
        return fail(error, error_size, "cannot read TB key set header");
    }
    static const uint8_t magic[8] = LAT_TB_KEY_SET_MAGIC;
    if (memcmp(header.magic, magic, sizeof(magic)) ||
        header.version != LAT_TB_KEY_SET_VERSION ||
        header.header_size != sizeof(header) ||
        header.record_count > max_records ||
        (expected_source && memcmp(header.source_sha256, expected_source, 32))) {
        errno = ENOEXEC;
        return fail(error, error_size, "TB key set header is invalid");
    }
    size_t bytes = (size_t)header.record_count * sizeof(LatTbKey);
    uint64_t end = sizeof(header) + (uint64_t)bytes;
    uint64_t size = status.st_size;
    if (size < end || size - end > capacity) {
        errno = ENOEXEC;
        return fail(error, error_size, "TB key set header is invalid");
    }
    if (size != end) {
        int seals = fcntl(fd, F_GET_SEALS);
        int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
        if (seals < 0 || (seals & required) != required ||
            pread(fd, config, size - end, end) != (ssize_t)(size - end)) {
            errno = ENOEXEC;
            return fail(error, error_size, "PE submission requires a sealed configuration");
        }
    }
    if (config_size) *config_size = size - end;
    LatTbKey *keys = bytes ? malloc(bytes) : NULL;
    if (bytes && !keys) {
        return fail(error, error_size, "out of memory reading TB key set");
    }
    if (read_all_at(fd, keys, bytes, sizeof(header))) {
        free(keys);
        return fail(error, error_size, "cannot read TB key records");
    }
    if (expected_sha256) {
        LatFileDigest *sum = lat_file_digest_new();
        uint8_t digest[32];
        gsize len = sizeof(digest);
        lat_file_digest_update(sum, (const uint8_t *)&header, sizeof(header));
        if (bytes) lat_file_digest_update(sum, (const uint8_t *)keys, bytes);
        lat_file_digest_get(sum, digest, &len);
        lat_file_digest_free(sum);
        if (memcmp(digest, expected_sha256, sizeof(digest))) {
            free(keys);
            errno = ENOEXEC;
            return fail(error, error_size, "original TB set digest mismatch");
        }
    }
    memcpy(set->source_sha256, header.source_sha256, 32);
    set->sequence = header.sequence;
    set->count = (size_t)header.record_count;
    set->keys = keys;
    if (sort_unique(set, flags, error, error_size)) {
        lat_tb_key_set_destroy(set);
        return -1;
    }
    return 0;
}

int lat_tb_key_set_read_fd_mode(int fd, const uint8_t expected_source[32],
    uint32_t flags, LatTbKeySet *set, char *error, size_t error_size)
{
    if (!key_mode_valid(flags)) {
        errno = EINVAL;
        return fail(error, error_size, "unsupported TB key mode");
    }
    return read_fd(fd, LAT_AOT_V2_TBSET_RECORD_LIMIT, expected_source,
                   NULL, flags, set, NULL, 0, NULL,
                   error, error_size);
}

int lat_tb_key_set_read_fd(int fd, const uint8_t expected_source[32],
                           LatTbKeySet *set, char *error, size_t error_size)
{
    return lat_tb_key_set_read_fd_mode(fd, expected_source, code64_flags,
                                       set, error, error_size);
}

int lat_tb_key_set_read_submission_fd(int fd, const uint8_t expected_source[32],
    LatTbKeySet *set, void *config, size_t capacity, size_t *config_size,
    char *error, size_t error_size)
{
    return read_fd(fd, LAT_AOT_V2_TBSET_RECORD_LIMIT, expected_source,
                   NULL, code64_flags, set, config, capacity,
                   config_size, error, error_size);
}

int lat_tb_key_set_read_file_mode(const char *path,
                                 const uint8_t expected_source[32],
                                 const uint8_t expected_sha256[32],
                                 uint32_t flags, LatTbKeySet *set,
                                 char *error, size_t error_size)
{
    if (!key_mode_valid(flags)) {
        errno = EINVAL;
        return fail(error, error_size, "unsupported TB key mode");
    }
    int fd = path ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK) : -1;
    if (fd < 0) {
        return fail(error, error_size, "cannot open TB key set: %s",
                    strerror(errno));
    }
    int result = read_fd(fd, TB_KEY_FILE_RECORDS_MAX, expected_source,
                         expected_sha256, flags, set,
                         NULL, 0, NULL, error, error_size);
    close(fd);
    return result;
}

int lat_tb_key_set_read_file_verified(const char *path,
                                      const uint8_t expected_source[32],
                                      const uint8_t expected_sha256[32],
                                      LatTbKeySet *set,
                                      char *error, size_t error_size)
{
    return lat_tb_key_set_read_file_mode(path, expected_source, expected_sha256,
                                        code64_flags, set, error, error_size);
}

int lat_tb_key_set_read_file(const char *path,
                             const uint8_t expected_source[32],
                             LatTbKeySet *set,
                             char *error, size_t error_size)
{
    return lat_tb_key_set_read_file_verified(path, expected_source, NULL, set,
                                             error, error_size);
}

static int write_all_at(int fd, const void *data, size_t size, off_t offset)
{
    const unsigned char *cursor = data;
    while (size) {
        ssize_t written = pwrite(fd, cursor, size, offset);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return -1;
        }
        cursor += written;
        size -= (size_t)written;
        offset += written;
    }
    return 0;
}

int lat_tb_key_set_write_fd_mode(int fd, const LatTbKeySet *set, uint32_t flags,
                                 char *error, size_t error_size)
{
    if (fd < 0 || !set || (set->count && !set->keys) ||
        set->count > TB_KEY_FILE_RECORDS_MAX ||
        !key_mode_valid(flags)) {
        errno = EINVAL;
        return fail(error, error_size, "invalid TB key set output");
    }
    for (size_t i = 0; i < set->count; i++) {
        if (!key_valid(&set->keys[i], flags) ||
            (i && key_compare(&set->keys[i - 1], &set->keys[i]) >= 0)) {
            errno = EINVAL;
            return fail(error, error_size,
                        "TB key set output is not sorted and unique");
        }
    }
    LatTbKeyFileHeader header = {
        .magic = LAT_TB_KEY_SET_MAGIC,
        .version = LAT_TB_KEY_SET_VERSION,
        .header_size = sizeof(header),
        .record_count = set->count,
        .sequence = set->sequence,
    };
    memcpy(header.source_sha256, set->source_sha256, 32);
    size_t bytes = set->count * sizeof(*set->keys);
    if (ftruncate(fd, 0) ||
        write_all_at(fd, &header, sizeof(header), 0) ||
        (bytes && write_all_at(fd, set->keys, bytes, sizeof(header)))) {
        return fail(error, error_size, "cannot write TB key set: %s",
                    strerror(errno));
    }
    return 0;
}

int lat_tb_key_set_write_fd(int fd, const LatTbKeySet *set,
                            char *error, size_t error_size)
{
    return lat_tb_key_set_write_fd_mode(fd, set, code64_flags, error, error_size);
}

int lat_tb_key_set_append_submission_config(int fd, const void *config,
    size_t size, char *error, size_t error_size)
{
    struct stat status;
    if (!config || !size || size > LAT_AOT_V2_PE_CONFIG_CAPACITY ||
        fstat(fd, &status) ||
        write_all_at(fd, config, size, status.st_size)) {
        return fail(error, error_size, "cannot write PE submission configuration");
    }
    return 0;
}

static int sources_match(const LatTbKeySet *left, const LatTbKeySet *right)
{
    return !memcmp(left->source_sha256, right->source_sha256, 32);
}

int lat_tb_key_set_union_mode(const LatTbKeySet *left, const LatTbKeySet *right,
    uint32_t flags, LatTbKeySet *result, char *error, size_t error_size)
{
    if (!key_mode_valid(flags) || !left || !right || !result ||
        result == left || result == right ||
        left->count > LAT_AOT_V2_TBSET_RECORD_LIMIT ||
        right->count > LAT_AOT_V2_TBSET_RECORD_LIMIT ||
        (left->count && !left->keys) || (right->count && !right->keys)) {
        errno = EINVAL;
        return fail(error, error_size, "cannot union TB key sets");
    }
    if (!sources_match(left, right)) {
        errno = EINVAL;
        return fail(error, error_size,
                    "cannot union TB key sets: source digest mismatch");
    }
    memset(result, 0, sizeof(*result));
    LatTbKeySet inputs[2] = { *left, *right };
    inputs[0].keys = NULL;
    inputs[1].keys = NULL;
    for (unsigned i = 0; i < 2; i++) {
        const LatTbKeySet *source = i ? right : left;
        size_t bytes = source->count * sizeof(LatTbKey);
        if (bytes) {
            inputs[i].keys = malloc(bytes);
            if (!inputs[i].keys) {
                fail(error, error_size, "out of memory merging TB key sets");
                goto failed;
            }
            memcpy(inputs[i].keys, source->keys, bytes);
        }
        if (sort_unique(&inputs[i], flags, error, error_size)) {
            goto failed;
        }
    }
    memcpy(result->source_sha256, left->source_sha256, 32);
    result->sequence = left->sequence > right->sequence ?
                       left->sequence : right->sequence;
    size_t capacity = inputs[0].count + inputs[1].count;
    if (capacity > LAT_AOT_V2_TBSET_RECORD_LIMIT) {
        capacity = LAT_AOT_V2_TBSET_RECORD_LIMIT;
    }
    result->keys = capacity ? malloc(capacity * sizeof(LatTbKey)) : NULL;
    if (capacity && !result->keys) {
        fail(error, error_size, "out of memory merging TB key sets");
        goto failed;
    }
    size_t i = 0, j = 0;
    while (i < inputs[0].count || j < inputs[1].count) {
        const LatTbKey *key;
        int order = i == inputs[0].count ? 1 :
                    j == inputs[1].count ? -1 :
                    key_compare(&inputs[0].keys[i], &inputs[1].keys[j]);
        if (order <= 0) {
            key = &inputs[0].keys[i++];
            if (!order) {
                j++;
            }
        } else {
            key = &inputs[1].keys[j++];
        }
        if (result->count == capacity) {
            errno = E2BIG;
            fail(error, error_size,
                 "cannot union TB key sets: unique union exceeds record limit %u",
                 LAT_AOT_V2_TBSET_RECORD_LIMIT);
            goto failed;
        }
        result->keys[result->count++] = *key;
    }
    lat_tb_key_set_destroy(&inputs[0]);
    lat_tb_key_set_destroy(&inputs[1]);
    return 0;
failed:
    lat_tb_key_set_destroy(&inputs[0]);
    lat_tb_key_set_destroy(&inputs[1]);
    lat_tb_key_set_destroy(result);
    return -1;
}

int lat_tb_key_set_union(const LatTbKeySet *left, const LatTbKeySet *right,
                         LatTbKeySet *result, char *error, size_t error_size)
{
    return lat_tb_key_set_union_mode(left, right, code64_flags, result,
                                     error, error_size);
}

int lat_tb_key_set_difference(const LatTbKeySet *known,
                              const LatTbKeySet *published,
                              LatTbKeySet *result,
                              char *error, size_t error_size)
{
    if (!known || !published || !result || !sources_match(known, published)) {
        errno = EINVAL;
        return fail(error, error_size, "cannot subtract TB key sets");
    }
    memset(result, 0, sizeof(*result));
    memcpy(result->source_sha256, known->source_sha256, 32);
    result->sequence = known->sequence;
    result->keys = known->count ? malloc(known->count * sizeof(LatTbKey)) :
                                  NULL;
    if (known->count && !result->keys) {
        return fail(error, error_size,
                    "out of memory subtracting TB key sets");
    }
    size_t i = 0, j = 0;
    while (i < known->count) {
        while (j < published->count &&
               key_compare(&published->keys[j], &known->keys[i]) < 0) {
            j++;
        }
        if (j == published->count ||
            key_compare(&known->keys[i], &published->keys[j])) {
            result->keys[result->count++] = known->keys[i];
        }
        i++;
    }
    return 0;
}

int lat_tb_key_set_contains(const LatTbKeySet *set,
                            uint64_t guest_rva, uint32_t flags)
{
    if (!set) {
        return 0;
    }
    LatTbKey wanted = { .guest_rva = guest_rva, .flags = flags };
    return bsearch(&wanted, set->keys, set->count, sizeof(*set->keys),
                   key_compare) != NULL;
}
