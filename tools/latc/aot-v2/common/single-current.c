#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-single-current.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CURRENT_GROUP "lat-aot-single-generation"
#define CURRENT_LIMIT 1024

static void hex_text(const uint8_t bytes[32], char hex[65])
{
    static const char alphabet[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        hex[i * 2] = alphabet[bytes[i] >> 4];
        hex[i * 2 + 1] = alphabet[bytes[i] & 15];
    }
    hex[64] = '\0';
}

static bool hex_bytes(const char *hex, uint8_t bytes[32])
{
    if (!hex || strlen(hex) != 64) {
        return false;
    }
    for (size_t i = 0; i < 32; ++i) {
        int hi = g_ascii_xdigit_value(hex[2 * i]);
        int lo = g_ascii_xdigit_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        bytes[i] = hi * 16 + lo;
    }
    return true;
}

static bool module_name_valid(const char module[LAT_SINGLE_CURRENT_MODULE_SIZE],
                              const char source[65])
{
    if (strncmp(module, source, 64) || module[64] != '-' ||
        memcmp(module + 129, ".so", 4)) {
        return false;
    }
    for (size_t i = 65; i < 129; ++i) {
        if (!g_ascii_isdigit(module[i]) && !(module[i] >= 'a' && module[i] <= 'f')) {
            return false;
        }
    }
    return true;
}

static int check_cache_file(int fd, struct stat *st)
{
    if (fstat(fd, st)) {
        return -1;
    }
    if (!S_ISREG(st->st_mode) || st->st_uid != geteuid() || st->st_nlink != 1 ||
        (st->st_mode & 0222) || st->st_size <= 0) {
        errno = ENOEXEC;
        return -1;
    }
    return 0;
}

char *lat_single_current_encode(const uint8_t source[32],
                                const LatSingleCurrent *current)
{
    char source_hex[65], build_hex[65], config_hex[65], module_hex[65];
    if (!source || !current || !current->sequence || current->sequence == UINT64_MAX) {
        errno = EINVAL;
        return NULL;
    }
    hex_text(source, source_hex);
    if (!module_name_valid(current->module, source_hex)) {
        errno = EINVAL;
        return NULL;
    }
    hex_text(current->build_id, build_hex);
    hex_text(current->config_sha256, config_hex);
    hex_text(current->module_sha256, module_hex);
    return g_strdup_printf("[" CURRENT_GROUP "]\nversion=6\n"
                           "source_blake3_256=%s\nbuild_id=%s\nconfig_sha256=%s\n"
                           "module=%s\nmodule_blake3_256=%s\npublished_sequence=%" G_GUINT64_FORMAT "\n",
                           source_hex, build_hex, config_hex, current->module,
                           module_hex, (guint64)current->sequence);
}

int lat_single_current_decode(const char *data, size_t size,
                              const uint8_t source[32],
                              LatSingleCurrent *current)
{
    if (!current) {
        errno = EINVAL;
        return -1;
    }
    *current = (LatSingleCurrent){0};
    if (!source || !data || !size || size >= CURRENT_LIMIT) {
        errno = ENOEXEC;
        return -1;
    }
    g_autoptr(GKeyFile) keys = g_key_file_new();
    if (!g_key_file_load_from_data(keys, data, size, G_KEY_FILE_NONE, NULL) ||
        g_key_file_get_integer(keys, CURRENT_GROUP, "version", NULL) != 6) {
        errno = ENOEXEC;
        return -1;
    }
    g_autofree char *module = g_key_file_get_string(keys, CURRENT_GROUP, "module", NULL);
    g_autofree char *build = g_key_file_get_string(keys, CURRENT_GROUP, "build_id", NULL);
    g_autofree char *config = g_key_file_get_string(keys, CURRENT_GROUP, "config_sha256", NULL);
    g_autofree char *hash = g_key_file_get_string(keys, CURRENT_GROUP, "module_blake3_256", NULL);
    LatSingleCurrent parsed = {0};
    if (!module || strlen(module) != sizeof(parsed.module) - 1 ||
        !hex_bytes(build, parsed.build_id) ||
        !hex_bytes(config, parsed.config_sha256) ||
        !hex_bytes(hash, parsed.module_sha256)) {
        errno = ENOEXEC;
        return -1;
    }
    memcpy(parsed.module, module, sizeof(parsed.module));
    parsed.sequence = g_key_file_get_uint64(keys, CURRENT_GROUP,
                                           "published_sequence", NULL);
    g_autofree char *canonical = lat_single_current_encode(source, &parsed);
    /* The round trip rejects duplicate keys, extra fields, and ambiguous encodings. */
    if (!canonical || strlen(canonical) != size || memcmp(canonical, data, size)) {
        errno = ENOEXEC;
        return -1;
    }
    *current = parsed;
    return 0;
}

int lat_single_current_read(int directory_fd, const uint8_t source[32],
                            LatSingleCurrent *current)
{
    if (!source || !current) {
        errno = EINVAL;
        return -1;
    }
    *current = (LatSingleCurrent){0};
    char hex[65], name[sizeof(hex) + sizeof(".current") - 1];
    hex_text(source, hex);
    snprintf(name, sizeof(name), "%s.current", hex);
    int fd = openat(directory_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return errno == ENOENT ? 1 : -1;
    }
    struct stat st;
    char data[CURRENT_LIMIT];
    int result = -1;
    if (check_cache_file(fd, &st)) {
        goto out;
    }
    if (st.st_size >= (off_t)sizeof(data)) {
        errno = ENOEXEC;
        goto out;
    }
    size_t done = 0;
    size_t size = st.st_size;
    while (done < size) {
        ssize_t n = read(fd, data + done, size - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            if (!n) errno = ENOEXEC;
            goto out;
        }
        done += n;
    }
    result = lat_single_current_decode(data, done, source, current);
out:
    {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
    }
    return result;
}

int lat_single_current_open_module(int directory_fd, const uint8_t source[32],
                                   const LatSingleCurrent *current)
{
    char hex[65];
    if (!source || !current) {
        errno = EINVAL;
        return -1;
    }
    hex_text(source, hex);
    if (!module_name_valid(current->module, hex)) {
        errno = ENOEXEC;
        return -1;
    }
    int fd = openat(directory_fd, current->module,
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (check_cache_file(fd, &st)) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    return fd;
}
