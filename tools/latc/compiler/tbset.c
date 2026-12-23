#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "tbset.h"
#include "lat-tb-key-set.h"
#include "lat-aot-v2.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fail(char *error, size_t size, const char *message)
{
    if (error && size) snprintf(error, size, "%s", message);
    return -1;
}

int latc_tbset_source_flags(const char *source, uint32_t *flags,
                            char *error, size_t error_size)
{
    int fd = open(source, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail(error, error_size, "cannot open TB key source");
    *flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;
    close(fd);
    return 0;
}
static int source_identity(const char *path, uint8_t digest[32],
                           uint64_t *base,
                           char *error, size_t error_size)
{
    const char *trusted_digest = getenv("LATC_TRUSTED_SOURCE_BLAKE3_256");
    bool digest_supplied = trusted_digest && strlen(trusted_digest) == 64;
    for (size_t i = 0; digest_supplied && i < 32; i++) {
        int high = g_ascii_xdigit_value(trusted_digest[i * 2]);
        int low = g_ascii_xdigit_value(trusted_digest[i * 2 + 1]);
        if (high < 0 || low < 0) {
            digest_supplied = false;
        } else {
            digest[i] = (uint8_t)((high << 4) | low);
        }
    }
    if (digest_supplied) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0 || latc_source_preferred_base_fd(fd, base, NULL, 0)) {
            if (fd >= 0) close(fd);
            goto malformed_trusted;
        }
        close(fd);
        return 0;
    }

    gchar *contents = NULL;
    gsize size = 0;
    GError *gerror = NULL;
    if (!g_file_get_contents(path, &contents, &size, &gerror)) {
        if (error && error_size) {
            snprintf(error, error_size, "%s: %s", path,
                     gerror ? gerror->message : "cannot read source");
        }
        g_clear_error(&gerror);
        return -1;
    }
    LatFileDigest *checksum = lat_file_digest_new();
    lat_file_digest_update(checksum, (const guchar *)contents, size);
    gsize digest_size = 32;
    lat_file_digest_get(checksum, digest, &digest_size);
    lat_file_digest_free(checksum);
    if (digest_size != 32) goto malformed;
    if (latc_source_preferred_base_data(contents, size, base, NULL, 0)) {
        goto malformed;
    }
    g_free(contents);
    return 0;

malformed:
    g_free(contents);
malformed_trusted:
    if (error && error_size) {
        snprintf(error, error_size,
                 "%s: cannot determine preferred guest base", path);
    }
    return -1;
}

static int tbset_apply(const char *path, const char *source_path,
                     const LatcExecRanges *ranges,
                     bool ignore_outside_exec,
                     uint8_t digest[32], char *error, size_t error_size)
{
    uint64_t load_base;
    LatTbKeySet set;
    if (source_identity(source_path, digest, &load_base,
                        error, error_size)) {
        return -1;
    }
    uint32_t key_flags = LAT_AOT_TB_PARALLEL | LAT_AOT_TB_CODE64;
    if (lat_tb_key_set_read_file_mode(path, digest, NULL, key_flags,
                                     &set, error, error_size)) {
        return -1;
    }
    for (size_t record = 0; record < set.count; record++) {
        const LatTbKey *key = &set.keys[record];
        if (key->guest_rva > UINT64_MAX - load_base) {
            lat_tb_key_set_destroy(&set);
            return fail(error, error_size, "TB key address overflows");
        }
        uint64_t pc = key->guest_rva + load_base;
        bool executable = latc_exec_ranges_contains(ranges, pc);
        if (!executable && !ignore_outside_exec) {
            if (error && error_size) {
                snprintf(error, error_size,
                         "%s: key %zu address 0x%" PRIx64
                         " is outside executable source sections",
                         path, record, pc);
            }
            lat_tb_key_set_destroy(&set);
            return -1;
        }
    }
    lat_tb_key_set_destroy(&set);
    return 0;
}

int latc_tbset_apply(const char *path, const char *source_path,
                     const LatcExecRanges *ranges,
                     bool ignore_outside_exec,
                     uint8_t digest[32], char *error, size_t error_size)
{
    return tbset_apply(path, source_path, ranges, ignore_outside_exec,
                       digest, error, error_size);
}
