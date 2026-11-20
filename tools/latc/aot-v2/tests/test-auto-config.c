#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "auto-config.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void run_case(int number)
{
    unsetenv("LATX_AOT_V2");
    unsetenv("LATX_AOT_V2_CACHE_DIR");
    unsetenv("LATX_AOT_V2_LATCD_SOCKET");
    unsetenv("LATX_AOT_V2_MODULE");
    unsetenv("LATX_AOT_V2_AUTOSTART");
    unsetenv("LATX_AOT_V2_SINGLE_GEN_READ_ONLY");
    unsetenv("LATX_AOT_V2_SINGLE_GEN_COLD");
    unsetenv("LATX_AOT_V2_COLLECT_ONLY");
    unsetenv("LATC_STRICT_AOT_COLLECT");
    int legacy = 1;
    bool explicit = false;
    if (number != 0) setenv("LATX_AOT_V2", "1", 1);
    if (number == 2) explicit = true;
    if (number == 3) legacy = 0;
    if (number == 4) setenv("LATX_AOT_V2", "0", 1);
    if (number == 5) setenv("LATX_AOT_V2", "invalid", 1);
    if (number == 6) {
        setenv("LATX_AOT_V2_CACHE_DIR", "/unused/cache", 1);
        setenv("LATX_AOT_V2_LATCD_SOCKET", "/unused/socket", 1);
    }
    if (number == 8) {
        unsetenv("LATX_AOT_V2");
        setenv("LATX_AOT_V2_CACHE_DIR", "/unused/cache", 1);
        setenv("LATX_AOT_V2_LATCD_SOCKET", "/unused/socket", 1);
    }
    if (number == 9) {
        setenv("LATX_AOT_V2", "0", 1);
        setenv("LATX_AOT_V2_CACHE_DIR", "/unused/cache", 1);
        setenv("LATX_AOT_V2_LATCD_SOCKET", "/unused/socket", 1);
    }
    if (number == 10) {
        legacy = 0;
        explicit = true;
    }
    if (number == 11) {
        setenv("LATX_AOT_V2_CACHE_DIR", "", 1);
        setenv("LATX_AOT_V2_LATCD_SOCKET", "/unused/socket", 1);
    }
    setenv("LATX_AOT_V2_AUTOSTART", "0", 1);
    lat_aot_config_environment();
    if (number == 7) lat_aot_config_option("LATX_AOT_V2", "0");
    char error[256];
    int selected_legacy = legacy;
    bool selected = false;
    int selection_rc = lat_aot_config_select(&selected_legacy, explicit,
                                            &selected, error, sizeof(error));
    assert((selection_rc != 0) == (number == 2 || number == 5));
    assert(lat_aot_cache_path() == NULL);
    assert(lat_aot_socket_path() == NULL);
    if (!selection_rc) {
        bool expected = number != 0 && number != 4 && number != 7 && number != 9;
        assert(selected == expected);
        assert(selected_legacy == (expected ? 0 : legacy));
    }
    int rc = lat_aot_config_init(&legacy, explicit, "/usr/bin", "/usr/lib", error, sizeof(error));
    assert((rc != 0) == (number == 2 || number == 5));
    if (!rc) {
        bool v2 = number != 0 && number != 4 && number != 7 && number != 9;
        assert(legacy == (v2 ? 0 : 1));
        assert((lat_aot_cache_path() != NULL) == v2);
        if (number == 6) {
            assert(!strcmp(lat_aot_cache_path(), "/unused/cache"));
            assert(!strcmp(lat_aot_socket_path(), "/unused/socket"));
        }
        if (number == 11) {
            assert(!*lat_aot_cache_path());
            assert(!strcmp(lat_aot_socket_path(), "/unused/socket"));
        }
        if (v2 && number != 6 && number != 8 && number != 11) {
            assert(lat_aot_socket_path());
            assert(strlen(lat_aot_socket_path()) < 108);
            assert(!lat_aot_ensure_daemon());
        }
    }
}

static void run_read_only_case(int number, const char *home)
{
    unsetenv("LATX_AOT_V2");
    unsetenv("LATX_AOT_V2_CACHE_DIR");
    unsetenv("LATX_AOT_V2_LATCD_SOCKET");
    unsetenv("LATX_AOT_V2_MODULE");
    unsetenv("LATX_AOT_V2_COLLECT_ONLY");
    unsetenv("LATC_STRICT_AOT_COLLECT");
    setenv("LATX_AOT_V2_AUTOSTART", "1", 1);
    unsetenv("LATX_AOT_V2_SINGLE_GEN_COLD");
    setenv("LATX_AOT_V2_SINGLE_GEN_READ_ONLY", number == 5 ? "bad" : "1", 1);
    if (number == 1) setenv("LATX_AOT_V2_CACHE_DIR", "/unused/cache", 1);
    if (number == 1 || number == 3) {
        setenv("LATX_AOT_V2_LATCD_SOCKET", "/unused/socket", 1);
    }
    if (number == 2) setenv("LATX_AOT_V2", "0", 1);
    if (number == 4) setenv("LATX_AOT_V2_MODULE", "/unused/module.so", 1);
    if (number == 6) setenv("LATX_AOT_V2_COLLECT_ONLY", "1", 1);
    lat_aot_config_environment();
    int legacy = 1;
    char error[256];
    int rc = lat_aot_config_init(&legacy, false, "/usr/bin", "/usr/lib",
                                 error, sizeof(error));
    assert((rc == 0) == (number < 2));
    if (rc) return;
    assert(!legacy && lat_aot_read_only());
    assert(!lat_aot_socket_path() && !lat_aot_ensure_daemon());
    assert(lat_aot_open_channel(error, sizeof(error)) < 0);
    const char *cache = lat_aot_cache_path();
    if (number == 0) {
        assert(!strncmp(cache, home, strlen(home)));
        assert(strstr(cache + strlen(home), "/.cache/lat-aot-v2/"));
        assert(access(cache, F_OK) == -1 && errno == ENOENT);
        char *state;
        assert(asprintf(&state, "%s/.local", home) > 0);
        assert(access(state, F_OK) == -1 && errno == ENOENT);
        free(state);
    } else {
        assert(!strcmp(cache, "/unused/cache"));
    }
}

static void run_cold_case(int number)
{
    unsetenv("LATX_AOT_V2");
    unsetenv("LATX_AOT_V2_SINGLE_GEN_READ_ONLY");
    unsetenv("LATX_AOT_V2_MODULE");
    setenv("LATX_AOT_V2_SINGLE_GEN_COLD", number == 5 ? "bad" : "1", 1);
    setenv("LATX_AOT_V2_CACHE_DIR", number == 1 ? "relative" : "/unused/cache", 1);
    setenv("LATX_AOT_V2_LATCD_SOCKET", number == 2 ? "" : "/unused/socket", 1);
    if (number == 3) setenv("LATX_AOT_V2_SINGLE_GEN_READ_ONLY", "1", 1);
    if (number == 4) setenv("LATX_AOT_V2_MODULE", "/unused/module.so", 1);
    if (number == 6) setenv("LATX_AOT_V2", "0", 1);
    lat_aot_config_environment();
    int legacy = 1;
    char error[256];
    int rc = lat_aot_config_init(&legacy, false, "/usr/bin", "/usr/lib",
                                 error, sizeof(error));
    assert((rc == 0) == (number == 0));
    if (!rc) {
        assert(!legacy && !lat_aot_read_only() && lat_aot_single_generation_cold());
        assert(!strcmp(lat_aot_cache_path(), "/unused/cache"));
        assert(!strcmp(lat_aot_socket_path(), "/unused/socket"));
    }
}

int main(void)
{
    const char *temporary = getenv("TMPDIR");
    assert(temporary);
    char *home = malloc(strlen(temporary) + 32);
    assert(home);
    sprintf(home, "%s/lat-auto-config-XXXXXX", temporary);
    assert(mkdtemp(home));
    setenv("HOME", home, 1);
    unsetenv("XDG_CACHE_HOME");
    unsetenv("XDG_STATE_HOME");
    unsetenv("XDG_RUNTIME_DIR");
    for (int i = 0; i < 26; i++) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            if (i < 7) run_read_only_case(i, home);
            else if (i < 14) run_cold_case(i - 7);
            else run_case(i - 14);
            _exit(0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && !WEXITSTATUS(status));
    }
    puts("auto-config mode matrix passed");
    return 0;
}
