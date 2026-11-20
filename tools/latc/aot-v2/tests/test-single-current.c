#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-single-current.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    uint8_t source[32], wrong_source[32] = {0};
    char source_hex[65], generation[65], file[73];
    memset(source, 0xab, sizeof(source));
    for (size_t i = 0; i < 64; i += 2) {
        source_hex[i] = 'a';
        source_hex[i + 1] = 'b';
    }
    source_hex[64] = '\0';
    memset(generation, 'c', 64);
    generation[64] = '\0';
    snprintf(file, sizeof(file), "%s.current", source_hex);

    LatSingleCurrent in = { .sequence = 23 }, out;
    snprintf(in.module, sizeof(in.module), "%s-%s.so", source_hex, generation);
    memset(in.build_id, 0xcd, sizeof(in.build_id));
    memset(in.config_sha256, 0xef, sizeof(in.config_sha256));
    memset(in.module_sha256, 0x13, sizeof(in.module_sha256));
    g_autofree char *text = lat_single_current_encode(source, &in);
    assert(text && !lat_single_current_decode(text, strlen(text), source, &out));
    assert(out.sequence == in.sequence && !strcmp(in.module, out.module));
    assert(!memcmp(in.build_id, out.build_id, sizeof(in.build_id)));
    assert(!memcmp(in.config_sha256, out.config_sha256, sizeof(in.config_sha256)));
    assert(!memcmp(in.module_sha256, out.module_sha256, sizeof(in.module_sha256)));
    assert(lat_single_current_decode(text, strlen(text), wrong_source, &out) == -1);
    assert(lat_single_current_decode(text, strlen(text) - 3, source, &out) == -1);
    const char *v3 = "{\"version\":3,\"module\":\"old.so\"}";
    assert(lat_single_current_decode(v3, strlen(v3), source, &out) == -1);
    g_autofree char *duplicate = g_strconcat(text, "version=4\n", NULL);
    assert(lat_single_current_decode(duplicate, strlen(duplicate), source, &out) == -1);
    g_autofree char *changed = g_strdup(text);
    strstr(changed, "config_sha256=")[14] = 'z';
    assert(lat_single_current_decode(changed, strlen(changed), source, &out) == -1);
    strcpy(changed, text);
    strstr(changed, "module=")[7 + 65] = '/';
    assert(lat_single_current_decode(changed, strlen(changed), source, &out) == -1);
    in.sequence = UINT64_MAX;
    assert(!lat_single_current_encode(source, &in));

    g_autofree char *directory = g_build_filename(g_get_tmp_dir(), "lat-single-current-XXXXXX", NULL);
    assert(g_mkdtemp(directory));
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    assert(lat_single_current_read(dir, source, &out) == 1 && errno == ENOENT);
    assert(!symlinkat("missing", dir, file));
    assert(lat_single_current_read(dir, source, &out) == -1 && errno == ELOOP);
    assert(!unlinkat(dir, file, 0));
    int fd = openat(dir, file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    assert(lat_single_current_read(dir, source, &out) == -1 && errno == ENOEXEC);
    assert(!fchmod(fd, 0444) && !close(fd));
    assert(!lat_single_current_read(dir, source, &out) && out.sequence == 23);
    assert(lat_single_current_open_module(dir, source, &out) == -1 && errno == ENOENT);
    assert(!symlinkat(file, dir, out.module));
    assert(lat_single_current_open_module(dir, source, &out) == -1 && errno == ELOOP);
    assert(!unlinkat(dir, out.module, 0));
    fd = openat(dir, out.module, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(fd >= 0 && write(fd, "module", 6) == 6);
    assert(lat_single_current_open_module(dir, source, &out) == -1 && errno == ENOEXEC);
    assert(!fchmod(fd, 0444) && !close(fd));
    fd = lat_single_current_open_module(dir, source, &out);
    assert(fd >= 0);
    assert(!unlinkat(dir, out.module, 0));
    char pinned[6];
    assert(read(fd, pinned, sizeof(pinned)) == sizeof(pinned));
    assert(!memcmp(pinned, "module", sizeof(pinned)) && !close(fd));
    assert(!unlinkat(dir, file, 0) && !close(dir) && !rmdir(directory));
    puts("test-single-current: PASS");
    return 0;
}
