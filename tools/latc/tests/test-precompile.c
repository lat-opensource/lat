#define _GNU_SOURCE

#include "lat-file-digest.h"
#include "precompile.h"
#include "latcd-protocol.h"
#include "lat-translation-config.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <glib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define IMAGE_SIZE 0x500
#define LOAD_ADDRESS UINT64_C(0x400000)

static void die(const char *message)
{
    fprintf(stderr, "test-precompile: %s\n", message);
    exit(1);
}

static void make_parent(const char *path)
{
    char *directory = g_path_get_dirname(path);
    if (g_mkdir_with_parents(directory, 0755)) die("mkdir failed");
    g_free(directory);
}

static void write_elf(const char *path, const char *interpreter,
                      const char *needed, const char *runpath)
{
    unsigned char image[IMAGE_SIZE] = {0};
    Elf64_Ehdr *header = (void *)image;
    memcpy(header->e_ident, ELFMAG, SELFMAG);
    header->e_ident[EI_CLASS] = ELFCLASS64;
    header->e_ident[EI_DATA] = ELFDATA2LSB;
    header->e_ident[EI_VERSION] = EV_CURRENT;
    header->e_type = ET_DYN;
    header->e_machine = EM_X86_64;
    header->e_version = EV_CURRENT;
    header->e_entry = LOAD_ADDRESS + (g_str_hash(path) & 0xff);
    header->e_ehsize = sizeof(*header);
    header->e_phoff = sizeof(*header);
    header->e_phentsize = sizeof(Elf64_Phdr);
    header->e_phnum = 1 + !!interpreter + !!needed;

    Elf64_Phdr *phdr = (void *)(image + header->e_phoff);
    phdr[0].p_type = PT_LOAD;
    phdr[0].p_offset = 0;
    phdr[0].p_vaddr = LOAD_ADDRESS;
    phdr[0].p_filesz = sizeof(image);
    phdr[0].p_memsz = sizeof(image);
    phdr[0].p_flags = PF_R | PF_X;
    phdr[0].p_align = 0x1000;
    unsigned int next = 1;
    if (interpreter) {
        size_t length = strlen(interpreter) + 1;
        memcpy(image + 0x200, interpreter, length);
        phdr[next].p_type = PT_INTERP;
        phdr[next].p_offset = 0x200;
        phdr[next].p_vaddr = LOAD_ADDRESS + 0x200;
        phdr[next].p_filesz = length;
        phdr[next].p_memsz = length;
        phdr[next].p_flags = PF_R;
        next++;
    }
    if (needed) {
        char *strings = (char *)image + 0x400;
        size_t needed_offset = 1;
        strcpy(strings + needed_offset, needed);
        size_t runpath_offset = needed_offset + strlen(needed) + 1;
        if (runpath) strcpy(strings + runpath_offset, runpath);
        size_t string_size = runpath_offset + (runpath ? strlen(runpath) + 1 : 0);
        Elf64_Dyn *dynamic = (void *)(image + 0x300);
        dynamic[0].d_tag = DT_STRTAB;
        dynamic[0].d_un.d_ptr = LOAD_ADDRESS + 0x400;
        dynamic[1].d_tag = DT_STRSZ;
        dynamic[1].d_un.d_val = string_size;
        dynamic[2].d_tag = DT_NEEDED;
        dynamic[2].d_un.d_val = needed_offset;
        unsigned int count = 3;
        if (runpath) {
            dynamic[count].d_tag = DT_RUNPATH;
            dynamic[count++].d_un.d_val = runpath_offset;
        }
        dynamic[count++].d_tag = DT_NULL;
        phdr[next].p_type = PT_DYNAMIC;
        phdr[next].p_offset = 0x300;
        phdr[next].p_vaddr = LOAD_ADDRESS + 0x300;
        phdr[next].p_filesz = count * sizeof(*dynamic);
        phdr[next].p_memsz = phdr[next].p_filesz;
        phdr[next].p_flags = PF_R;
    }
    make_parent(path);
    if (!g_file_set_contents(path, (const char *)image, sizeof(image), NULL)) {
        die("write ELF failed");
    }
}

static bool contains_guest(GPtrArray *dependencies, const char *path)
{
    for (guint i = 0; i < dependencies->len; i++) {
        LatcdPrecompileDependency *dependency =
            g_ptr_array_index(dependencies, i);
        if (!strcmp(dependency->guest_path, path)) return true;
    }
    return false;
}

static void send_test_response(int client, const LatcdResponseV2 *response)
{
    char error[256];
    if (latcd_send_response(client, response, error, sizeof(error))) {
        die(error);
    }
    close(client);
}

static unsigned remove_analysis_markers(const char *root)
{
    GDir *dir = g_dir_open(root, 0, NULL);
    if (!dir) die("cannot open test directory");
    unsigned count = 0;
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        if (!g_str_has_suffix(name, ".tbset")) continue;
        g_autofree char *path = g_build_filename(root, name, NULL);
        if (unlink(path)) die("cannot remove analysis marker");
        count++;
    }
    g_dir_close(dir);
    return count;
}

static void test_backpressure(const char *root, GPtrArray *dependencies,
                              unsigned jobs, bool fail_compile, const char *manifest,
                              bool wide, bool reject_groups)
{
    char *socket_path = g_build_filename(root, "test.sock", NULL);
    char *compiler = g_build_filename(root, "fake-latc", NULL);
    const char script[] =
        "#!/bin/sh\n"
        "set -eC\n"
        ": > \"${0%/*}/${4##*/}\"\n"
        "if [ -e \"${0%/*}/fail-analysis\" ] && [ \"${2##*/}\" = helper ]; then exit 7; fi\n"
        ": > \"$4\"\n"
        "case ${2##*/} in libc.so.6) echo static_tb_keys=1048576;; *) echo static_tb_keys=1;; esac\n";
    if (!g_file_set_contents(compiler, script, -1, NULL) ||
        chmod(compiler, 0700)) {
        die("fake compiler failed");
    }
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlen(socket_path) >= sizeof(address.sun_path)) {
        die("socket too long");
    }
    strcpy(address.sun_path, socket_path);
    if (listener < 0 || bind(listener, (void *)&address, sizeof(address)) ||
        listen(listener, 8)) {
        die("listen failed");
    }
    int config_fd = -1;
    if (manifest) {
        char bytes[LAT_TRANSLATION_CONFIG_HEADER_SIZE] = {0};
        config_fd = memfd_create("test-effective", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (config_fd < 0 || write(config_fd, bytes, sizeof(bytes)) != sizeof(bytes) ||
            fcntl(config_fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE)) {
            die("cannot stage test configuration");
        }
        g_autofree char *invalid = g_build_filename(root, "invalid", NULL);
        const char invalid_manifest[] = "/usr/bin/app\nrelative\n";
        if (!g_file_set_contents(invalid, invalid_manifest, -1, NULL) ||
            !latcd_run_precompile_manifest(socket_path, root, compiler, invalid, jobs, config_fd) ||
            remove_analysis_markers(root) || unlink(invalid)) {
            die("invalid manifest was not rejected before analysis");
        }
        g_autofree char *fail = g_build_filename(root, "fail-analysis", NULL);
        struct pollfd peer = { .fd = listener, .events = POLLIN };
        alarm(30);
        if (!g_file_set_contents(fail, "", 0, NULL) ||
            !latcd_run_precompile_manifest(socket_path, root, compiler, manifest, jobs, config_fd) ||
            poll(&peer, 1, 0) != 0 ||
            remove_analysis_markers(root) != dependencies->len || unlink(fail)) {
            die("failed analysis submitted work or lost a source");
        }
        alarm(0);
    }
    pid_t child = fork();
    if (child < 0) {
        die("fork failed");
    }
    if (!child) {
        alarm(30);
        unsigned pending = 0, completed = 0, rejected = 0;
        unsigned groups = 0;
        unsigned grouped = 0;
        bool *accepted = g_new0(bool, dependencies->len);
        bool *released = g_new0(bool, dependencies->len);
        unsigned capacity = wide ? 4 : manifest ? 2 : 1;
        unsigned observers = MIN(capacity, jobs);
        unsigned held = 0;
        int held_client[2];
        LatcdResponseV2 held_response[2];
        while (completed < dependencies->len) {
            int client = accept(listener, NULL, NULL), source = -1, keys = -1;
            int config = -1;
            LatcdRequestV2 request = {0};
            char error[256];
            if (client < 0 || latcd_receive_request_with_config(client, &request,
                    &source, &keys, &config, NULL, error, sizeof(error))) {
                die("request failed");
            }
            struct stat actual;
            if (fstat(source, &actual)) {
                die("source stat failed");
            }
            LatcdResponseV2 response = {
                .magic = LATCD_RESPONSE_MAGIC,
                .version = LATCD_PROTOCOL_VERSION,
                .size = sizeof(response), .request_id = request.request_id,
            };
            if (request.operation == LATCD_OP_READY_STATIC_GROUP) {
                LatcdStaticGroupEntry entries[LATCD_MAX_STATIC_GROUP];
                ssize_t size = pread(source, entries, sizeof(entries), 0);
                const int required = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE;
                int seals = fcntl(source, F_GET_SEALS);
                if (!manifest || config >= 0 || keys >= 0 ||
                    size < (ssize_t)(2 * sizeof(entries[0])) ||
                    size % sizeof(entries[0]) ||
                    size > (ssize_t)(capacity * sizeof(entries[0])) ||
                    seals < 0 || (seals & required) != required) {
                    die("invalid static group framing");
                }
                unsigned count = size / sizeof(entries[0]);
                for (unsigned i = 0; i < count; i++) {
                    uint64_t seq = entries[i].accepted_sequence;
                    if (!seq || seq > dependencies->len || !accepted[seq - 1] || released[seq - 1]) {
                        die("group included a source that was not newly accepted");
                    }
                    LatcdPrecompileDependency *dep = g_ptr_array_index(dependencies, seq - 1);
                    if (memcmp(dep->source_sha256, entries[i].source_sha256,
                               sizeof(entries[i].source_sha256))) {
                        die("group source identity mismatch");
                    }
                    released[seq - 1] = !reject_groups;
                }
                groups++;
                grouped += reject_groups ? 0 : count;
                if (reject_groups) {
                    response.status = LATCD_STATUS_BAD_REQUEST;
                    g_strlcpy(response.message, "fixture group rejection", sizeof(response.message));
                }
                close(source);
                send_test_response(client, &response);
                continue;
            }
            guint index;
            for (index = 0; index < dependencies->len; index++) {
                LatcdPrecompileDependency *dep =
                    g_ptr_array_index(dependencies, index);
                struct stat expected;
                if (stat(dep->host_path, &expected)) {
                    die("dependency stat failed");
                }
                if (actual.st_ino == expected.st_ino &&
                    actual.st_dev == expected.st_dev) {
                    break;
                }
            }
            if (index == dependencies->len) {
                die("unknown source");
            }
            close(source);
            if (keys >= 0) close(keys);
            if (config >= 0) close(config);
            if (request.operation == (manifest ? LATCD_OP_SUBMIT_SINGLE_STATIC_KEYS :
                                                 LATCD_OP_SUBMIT_STATIC_KEYS)) {
                LatcdPrecompileDependency *dep = g_ptr_array_index(dependencies, index);
                bool startup = !strcmp(dep->guest_path, "/usr/bin/app") ||
                               !strcmp(dep->guest_path, "/usr/bin/helper");
                uint32_t priority = wide && !strcmp(dep->guest_path, "/usr/lib/libc.so.6") ?
                    LATCD_PRIORITY_OFFLINE_HEAVY : startup ? LATCD_PRIORITY_STARTUP : LATCD_PRIORITY_LIBRARY;
                if ((config >= 0) != (manifest != NULL) ||
                    request.priority != priority) {
                    die("submission lost configuration or priority");
                }
                if (pending == capacity) {
                    response.status = LATCD_STATUS_QUEUE_FULL;
                    rejected++;
                } else {
                    if (accepted[index]) {
                        die("duplicate accepted dependency");
                    }
                    accepted[index] = true;
                    pending++;
                    response.accepted_sequence = index + 1;
                }
            } else if (request.operation == LATCD_OP_FLUSH_SOURCE) {
                if (!accepted[index] || !pending ||
                    (manifest && !reject_groups && !released[index])) {
                    die("invalid flush");
                }
                if (index == 0 && fail_compile) {
                    response.status = LATCD_STATUS_COMPILE_FAILED;
                    g_strlcpy(response.message, "fixture compile failure", sizeof(response.message));
                }
                response.published_sequence = index + 1;
                held_client[held] = client;
                held_response[held++] = response;
                /* A serial client cannot receive the first reply until it sends both. */
                if (held == observers || completed + held == dependencies->len) {
                    pending -= held;
                    completed += held;
                    while (held) {
                        held--;
                        send_test_response(held_client[held], &held_response[held]);
                    }
                }
                continue;
            } else {
                die("unexpected operation");
            }
            send_test_response(client, &response);
        }
        if ((jobs > 1) != !!rejected || pending ||
            (manifest && (!groups || grouped != (reject_groups ? 0 : dependencies->len)))) {
            die("backpressure not exercised");
        }
        close(listener);
        _exit(0);
    }
    close(listener);
    alarm(30);
    int result = manifest ? latcd_run_precompile_manifest(socket_path, root,
        compiler, manifest, jobs, config_fd) :
        latcd_run_precompile(socket_path, root, compiler, "/usr/bin/app", jobs);
    if (config_fd >= 0) close(config_fd);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) || result != fail_compile) {
        die("precompile backpressure result mismatch");
    }
    alarm(0);
    if (remove_analysis_markers(root) != dependencies->len) {
        die("wrong number of static analyses");
    }
    unlink(socket_path);
    unlink(compiler);
    g_free(compiler);
    g_free(socket_path);
}

int main(void)
{
    /* This fake daemon only implements submission and flush. */
    g_setenv("LATCD_OFFLINE_CFG_REUSE", "0", TRUE);
    GError *gerror = NULL;
    char *root = g_dir_make_tmp("latcd-precompile-test-XXXXXX", &gerror);
    if (!root) die(gerror ? gerror->message : "temporary directory failed");
    char *main_path = g_build_filename(root, "usr/bin/app", NULL);
    char *loader_path = g_build_filename(root, "usr/lib/loader.so", NULL);
    char *dep_path = g_build_filename(root, "usr/lib/libdep.so", NULL);
    char *libc_path = g_build_filename(root, "usr/lib/libc.so.6", NULL);
    char *loader_link = g_build_filename(root, "lib64/ld.so", NULL);
    write_elf(main_path, "/lib64/ld.so", "libdep.so", "$ORIGIN/../lib");
    write_elf(loader_path, NULL, NULL, NULL);
    write_elf(dep_path, NULL, "libc.so.6", NULL);
    write_elf(libc_path, NULL, NULL, NULL);
    make_parent(loader_link);
    if (symlink("../usr/lib/loader.so", loader_link)) die("symlink failed");

    GPtrArray *dependencies = NULL;
    char error[512] = {0};
    if (latcd_precompile_collect(root, "/usr/bin/app", &dependencies,
                                 error, sizeof(error))) die(error);
    if (dependencies->len != 4 ||
        !contains_guest(dependencies, "/usr/bin/app") ||
        !contains_guest(dependencies, "/usr/lib/loader.so") ||
        !contains_guest(dependencies, "/usr/lib/libdep.so") ||
        !contains_guest(dependencies, "/usr/lib/libc.so.6")) {
        for (guint i = 0; i < dependencies->len; i++) {
            LatcdPrecompileDependency *dependency =
                g_ptr_array_index(dependencies, i);
            fprintf(stderr, "unexpected dependency: %s\n",
                    dependency->guest_path);
        }
        die("dependency closure mismatch");
    }
    test_backpressure(root, dependencies, 1, false, NULL, false, false);
    test_backpressure(root, dependencies, 4, false, NULL, false, false);
    test_backpressure(root, dependencies, 4, true, NULL, false, false);

    g_autofree char *manifest = g_build_filename(root, "roots", NULL);
    g_autofree char *alias = g_build_filename(root, "alt/bin/app", NULL);
    g_autofree char *original = NULL;
    gsize length;
    make_parent(alias);
    if (!g_file_get_contents(main_path, &original, &length, NULL) ||
        !g_file_set_contents(alias, original, length, NULL) ||
        !g_file_set_contents(manifest, "/usr/bin/app\r\n/alt/bin/app\n"
            "/usr/bin/helper\n\n/usr/bin/app\n", -1, NULL)) {
        die("cannot write manifest fixtures");
    }
    const char *extra[] = { "/usr/bin/helper", "/alt/lib/libdep.so" };
    for (size_t i = 0; i < G_N_ELEMENTS(extra); i++) {
        LatcdPrecompileDependency *dep = g_new0(LatcdPrecompileDependency, 1);
        dep->offline_client = -1;
        dep->offline_tbset = -1;
        dep->guest_path = g_strdup(extra[i]);
        dep->host_path = g_build_filename(root, extra[i], NULL);
        write_elf(dep->host_path, i == 0 ? "/lib64/ld.so" : NULL,
                  i == 0 ? "libdep.so" : "libc.so.6", i == 0 ? "$ORIGIN/../lib" : "$ORIGIN");
        g_ptr_array_add(dependencies, dep);
        g_autofree char *image = NULL;
        gsize size;
        if (!g_file_get_contents(dep->host_path, &image, &size, NULL)) die("cannot read fixture source");
        g_autofree char *sha = lat_file_digest_hex((const guchar *)image, size);
        g_strlcpy(dep->source_sha256, sha, sizeof(dep->source_sha256));
    }
    test_backpressure(root, dependencies, 4, true, manifest, false, false);
    g_setenv("LATCD_OFFLINE_LOOKAHEAD", "6", TRUE);
    test_backpressure(root, dependencies, 2, false, manifest, true, false);
    test_backpressure(root, dependencies, 2, true, manifest, true, true);
    for (guint i = 4; i < dependencies->len; i++) {
        LatcdPrecompileDependency *dep = g_ptr_array_index(dependencies, i);
        unlink(dep->host_path);
    }
    unlink(alias);
    unlink(manifest);
    rmdir(g_build_filename(root, "alt/bin", NULL));
    rmdir(g_build_filename(root, "alt/lib", NULL));
    rmdir(g_build_filename(root, "alt", NULL));
    g_ptr_array_free(dependencies, TRUE);
    if (unlink(libc_path)) die("unlink failed");
    dependencies = NULL;
    if (!latcd_precompile_collect(root, "/usr/bin/app", &dependencies,
                                  error, sizeof(error))) {
        die("missing recursive dependency was accepted");
    }

    unlink(loader_link);
    unlink(dep_path);
    unlink(loader_path);
    unlink(main_path);
    rmdir(g_build_filename(root, "lib64", NULL));
    rmdir(g_build_filename(root, "usr/bin", NULL));
    rmdir(g_build_filename(root, "usr/lib", NULL));
    rmdir(g_build_filename(root, "usr", NULL));
    rmdir(root);
    g_free(loader_link);
    g_free(libc_path);
    g_free(dep_path);
    g_free(loader_path);
    g_free(main_path);
    g_free(root);
    puts("test-precompile: ok");
    return 0;
}
