#define _GNU_SOURCE

#define main latcd_program_main
#include "../../latcd/main.c"
#undef main

#include "latcd-client.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int test_fail(const char *message)
{
    fprintf(stderr, "test-latcd-session: %s\n", message);
    return 1;
}

static int sealed_test_config_fd(void)
{
    LatTranslationConfig config;
    if (lat_translation_config_init(&config, LATC_BUILD_ID,
            LAT_CONFIG_ABI_X86_64, 1, NULL, 0)) {
        return -1;
    }
    config.compatibility_complete = true;
    config.values[LAT_CONFIG_PARALLEL] = 1;
    GBytes *encoded = NULL;
    if (lat_translation_config_encode(&config, &encoded, NULL, 0)) {
        return -1;
    }
    gsize size = 0;
    const void *data = g_bytes_get_data(encoded, &size);
    int fd = memfd_create("test-session-config",
                          MFD_CLOEXEC | MFD_ALLOW_SEALING);
    bool ok = fd >= 0 && write(fd, data, size) == (ssize_t)size &&
              !fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW |
                     F_SEAL_SHRINK | F_SEAL_SEAL);
    if (!ok && fd >= 0) {
        close(fd);
        fd = -1;
    }
    g_bytes_unref(encoded);
    return fd;
}

static uint64_t stats_counter(const char *stats, const char *name)
{
    char *contents = NULL;
    if (g_file_get_contents(stats, &contents, NULL, NULL)) {
        char *field = g_strdup_printf("\"%s\":", name);
        char *position = strstr(contents, field);
        uint64_t value = UINT64_MAX;
        if (position) {
            position += strlen(field);
            char *end = NULL;
            errno = 0;
            value = g_ascii_strtoull(position, &end, 10);
            if (errno || end == position) value = UINT64_MAX;
        }
        g_free(field);
        g_free(contents);
        return value;
    }
    return UINT64_MAX;
}

static bool wait_counter(const char *stats, const char *name, uint64_t expected)
{
    for (unsigned attempt = 0; attempt < 120; attempt++) {
        if (stats_counter(stats, name) == expected) return true;
        g_usleep(50 * 1000);
    }
    fprintf(stderr, "test-latcd-session: timed out waiting for %s=%" PRIu64
            " (actual=%" PRIu64 ")\n", name, expected,
            stats_counter(stats, name));
    return false;
}

static void sleep_ms(unsigned milliseconds)
{
    g_usleep((gulong)milliseconds * 1000);
}

static pid_t start_daemon_with_compiler(const char *socket_path,
                                        const char *cache,
                                        const char *stats,
                                        const char *compiler)
{
    LatcdConfig config = {
        .socket_path = socket_path,
        .cache_dir = cache,
        .compiler = compiler,
        .runner = "/bin/true",
        .runtime_dir = "/",
        .stats_path = stats,
        .max_input = 4096,
        .address_space_limit = UINT64_C(1) << 30,
        .file_size_limit = UINT64_C(1) << 20,
        .max_queue_bytes = 4096,
        .max_cache_bytes = UINT64_C(1) << 20,
        .max_jobs = 8,
        .workers = 1,
        .max_negative = 8,
        .negative_ms = 100,
        .cpu_seconds = 10,
        .open_files = 32,
        .session_lease_ms = 800,
        .session_close_ms = 300,
    };
    pid_t daemon = fork();
    if (daemon < 0) return -1;
    if (!daemon) {
        _exit(run_service(&config));
    }
    for (unsigned attempt = 0; attempt < 500; attempt++) {
        if (!access(socket_path, F_OK)) return daemon;
        if (waitpid(daemon, NULL, WNOHANG) == daemon) return -1;
        g_usleep(10 * 1000);
    }
    kill(daemon, SIGKILL);
    waitpid(daemon, NULL, 0);
    return -1;
}

static pid_t start_daemon(const char *socket_path, const char *cache,
                          const char *stats)
{
    return start_daemon_with_compiler(socket_path, cache, stats, "/bin/true");
}

static void stop_daemon(pid_t daemon)
{
    kill(daemon, SIGTERM);
    int status;
    while (waitpid(daemon, &status, 0) < 0 && errno == EINTR) {
    }
}

static int session_request(uint32_t operation, const char *socket_path,
                           uint64_t session, uint64_t participant,
                           bool expected_success)
{
    char error[256] = {0};
    int result;
    if (operation == LATCD_OP_SESSION_ATTACH) {
        result = latcd_client_session_attach(socket_path, session, participant,
                                             error, sizeof(error));
    } else if (operation == LATCD_OP_SESSION_HEARTBEAT) {
        result = latcd_client_session_heartbeat(socket_path, session,
                                                participant, error,
                                                sizeof(error));
    } else {
        result = latcd_client_session_detach(socket_path, session, participant,
                                             error, sizeof(error));
    }
    if ((!result) != expected_success) {
        fprintf(stderr, "test-latcd-session: operation=%u: %s\n",
                operation, error[0] ? error : "unexpected result");
        return -1;
    }
    return 0;
}

static int write_test_tbset(const char *path, const uint8_t digest[32],
                            uint64_t rva)
{
    LatTbKey key = { .guest_rva = rva, .flags = 3 };
    LatTbKeySet set = { .keys = &key, .count = 1 };
    memcpy(set.source_sha256, digest, sizeof(set.source_sha256));
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    char error[128] = {0};
    int result = lat_tb_key_set_write_fd(fd, &set, error, sizeof(error));
    if (!result && close(fd)) result = -1;
    else if (result) close(fd);
    return result;
}

static int test_deferred_request(const char *work)
{
    char *socket_path = g_build_filename(work, "deferred.sock", NULL);
    char *cache = g_build_filename(work, "deferred-cache", NULL);
    char *stats = g_build_filename(work, "deferred-stats.json", NULL);
    char *compiler = g_build_filename(work, "deferred-compiler", NULL);
    char *source_path = g_build_filename(work, "deferred-source", NULL);
    char *keys1 = g_build_filename(work, "deferred-1.tbset", NULL);
    char *keys2 = g_build_filename(work, "deferred-2.tbset", NULL);
    const char script[] = "#!/bin/sh\nsleep 3\nexit 1\n";
    if (!g_file_set_contents(compiler, script, sizeof(script) - 1, NULL) ||
        chmod(compiler, 0700)) {
        return test_fail("cannot create deferred compiler");
    }

    struct {
        Elf64_Ehdr header;
        Elf64_Phdr load;
    } elf = {0};
    memcpy(elf.header.e_ident, ELFMAG, SELFMAG);
    elf.header.e_ident[EI_CLASS] = ELFCLASS64;
    elf.header.e_ident[EI_DATA] = ELFDATA2LSB;
    elf.header.e_machine = EM_X86_64;
    elf.header.e_type = ET_EXEC;
    elf.header.e_phoff = sizeof(Elf64_Ehdr);
    elf.header.e_phentsize = sizeof(Elf64_Phdr);
    elf.header.e_phnum = 1;
    elf.load.p_type = PT_LOAD;
    elf.load.p_flags = PF_R | PF_X;
    elf.load.p_filesz = sizeof(elf);
    elf.load.p_memsz = sizeof(elf);
    if (!g_file_set_contents(source_path, (void *)&elf, sizeof(elf), NULL)) {
        return test_fail("cannot create deferred source");
    }
    char *digest_text = lat_file_digest_hex((const guchar *)&elf, sizeof(elf));
    uint8_t digest[32];
    if (!digest_text || hex_digest(digest_text, digest)) {
        g_free(digest_text);
        return test_fail("cannot hash deferred source");
    }
    g_free(digest_text);
    if (write_test_tbset(keys1, digest, 0x10) ||
        write_test_tbset(keys2, digest, 0x20)) {
        return test_fail("cannot create deferred key sets");
    }

    pid_t daemon = start_daemon_with_compiler(socket_path, cache, stats,
                                               compiler);
    if (daemon < 0) return test_fail("cannot start deferred service");
    const uint64_t session = UINT64_C(0x3333333333333333);
    if (session_request(LATCD_OP_SESSION_ATTACH, socket_path, session, 7, true)) {
        return test_fail("cannot attach deferred session");
    }
    int source_fd = open(source_path, O_RDONLY | O_CLOEXEC);
    int keys1_fd = open(keys1, O_RDONLY | O_CLOEXEC);
    int keys2_fd = open(keys2, O_RDONLY | O_CLOEXEC);
    char error[256] = {0};
    int config_fd = sealed_test_config_fd();
    if (source_fd < 0 || keys1_fd < 0 || keys2_fd < 0 || config_fd < 0 ||
        latcd_client_submit_session_keys_fd(
            socket_path, session, source_fd, keys1_fd, config_fd,
            LATCD_PRIORITY_LIBRARY, 1001, error, sizeof(error)) ||
        latcd_client_submit_session_keys_fd(
            socket_path, session, source_fd, keys2_fd, config_fd,
            LATCD_PRIORITY_LIBRARY, 1002, error, sizeof(error))) {
        fprintf(stderr, "test-latcd-session: deferred submit: %s\n", error);
        return test_fail("cannot submit deferred keys");
    }
    close(keys1_fd);
    close(keys2_fd);
    close(source_fd);
    close(config_fd);
    if (!wait_counter(stats, "deferred_sources", 1) ||
        !wait_counter(stats, "queued", 0) ||
        !wait_counter(stats, "active_jobs", 0) ||
        !wait_counter(stats, "compiled", 0) ||
        !wait_counter(stats, "deduplicated", 1)) {
        return test_fail("session keys were compiled before close");
    }
    if (session_request(LATCD_OP_SESSION_DETACH, socket_path, session, 7, true) ||
        !wait_counter(stats, "session_close_events", 1) ||
        !wait_counter(stats, "deferred_sources", 0) ||
        !wait_counter(stats, "queued", 1) ||
        !wait_counter(stats, "active_jobs", 1)) {
        return test_fail("session close did not schedule exactly one job");
    }
    stop_daemon(daemon);
    g_free(keys2);
    g_free(keys1);
    g_free(source_path);
    g_free(compiler);
    g_free(stats);
    g_free(cache);
    g_free(socket_path);
    return 0;
}

int main(void)
{
    const char *temporary = getenv("TMPDIR");
    char *fallback = NULL;
    if (!temporary || !*temporary) {
        const char *home = getenv("HOME");
        if (!home || asprintf(&fallback, "%s/tmp", home) < 0) {
            return test_fail("cannot locate temporary directory");
        }
        temporary = fallback;
    }
    char *work = g_strdup_printf("%s/test-latcd-session.XXXXXX", temporary);
    g_free(fallback);
    if (!mkdtemp(work) || chmod(work, 0700)) {
        return test_fail("cannot create test directory");
    }
    char *socket_path = g_build_filename(work, "latcd.sock", NULL);
    char *cache = g_build_filename(work, "cache", NULL);
    char *stats = g_build_filename(work, "stats.json", NULL);
    const uint64_t session_a = UINT64_C(0x1111111111111111);
    const uint64_t session_b = UINT64_C(0x2222222222222222);

    pid_t daemon = start_daemon(socket_path, cache, stats);
    if (daemon < 0) return test_fail("cannot start session service");
    if (session_request(LATCD_OP_SESSION_ATTACH, socket_path, session_a, 1, true) ||
        session_request(LATCD_OP_SESSION_ATTACH, socket_path, session_a, 2, true) ||
        session_request(LATCD_OP_SESSION_ATTACH, socket_path, session_b, 3, true) ||
        !wait_counter(stats, "sessions_active", 2) ||
        !wait_counter(stats, "session_participants", 3)) {
        return test_fail("initial session attachment accounting failed");
    }
    if (session_request(LATCD_OP_SESSION_DETACH, socket_path, session_a, 1, true) ||
        session_request(LATCD_OP_SESSION_DETACH, socket_path, session_a, 2, true) ||
        !wait_counter(stats, "session_detaches", 2) ||
        !wait_counter(stats, "session_participants", 1)) {
        return test_fail("participant detach accounting failed");
    }

    /* A late participant cancels the pending close before the close grace. */
    sleep_ms(100);
    if (session_request(LATCD_OP_SESSION_ATTACH, socket_path, session_a, 4, true) ||
        !wait_counter(stats, "sessions_active", 2)) {
        return test_fail("pending session close was not cancelled");
    }
    for (unsigned i = 0; i < 3; i++) {
        sleep_ms(200);
        if (session_request(LATCD_OP_SESSION_HEARTBEAT, socket_path,
                            session_a, 4, true)) {
            return test_fail("live session heartbeat failed");
        }
    }
    if (stats_counter(stats, "session_close_events") != 0 ||
        session_request(LATCD_OP_SESSION_DETACH, socket_path,
                        session_a, 4, true)) {
        return test_fail("heartbeat did not keep the session open");
    }

    /* B is never detached or refreshed; A closes normally and B by lease. */
    if (!wait_counter(stats, "session_close_events", 2) ||
        !wait_counter(stats, "sessions_active", 0) ||
        !wait_counter(stats, "sessions_closed", 2) ||
        stats_counter(stats, "session_leases_expired") < 1) {
        return test_fail("session close or lease expiry did not converge");
    }
    if (session_request(LATCD_OP_SESSION_ATTACH, socket_path,
                        session_a, 5, false) ||
        session_request(LATCD_OP_SESSION_DETACH, socket_path,
                        session_a, 5, true) ||
        stats_counter(stats, "session_close_events") != 2) {
        return test_fail("closed session was resurrected or closed twice");
    }
    stop_daemon(daemon);

    /* Session state is memory-only: a daemon restart must not reuse tombstones. */
    daemon = start_daemon(socket_path, cache, stats);
    if (daemon < 0) return test_fail("cannot restart session service");
    if (session_request(LATCD_OP_SESSION_ATTACH, socket_path,
                        session_a, 6, true) ||
        !wait_counter(stats, "session_attaches", 1) ||
        !wait_counter(stats, "sessions_active", 1) ||
        stats_counter(stats, "session_close_events") != 0) {
        return test_fail("daemon restart reused stale session state");
    }
    if (session_request(LATCD_OP_SESSION_DETACH, socket_path,
                        session_a, 6, true)) {
        return test_fail("restarted daemon detach failed");
    }
    stop_daemon(daemon);

    if (test_deferred_request(work)) return 1;

    g_free(stats);
    g_free(cache);
    g_free(socket_path);
    g_free(work);
    puts("latcd session lifecycle tests: PASS");
    return 0;
}
