#define _GNU_SOURCE
#define main latcd_program_main
#include "../../latcd/main.c"
#undef main
#include "lat-translation-config.h"
#include "latcd-client.h"
#include <sys/mman.h>

enum { ELF_FIXTURE_SIZE = 0x1000 };

static void build_elf_fixture(uint8_t data[ELF_FIXTURE_SIZE])
{
    memset(data, 0, ELF_FIXTURE_SIZE);
    Elf64_Ehdr *header = (void *)data;
    memcpy(header->e_ident, ELFMAG, SELFMAG);
    header->e_ident[EI_CLASS] = ELFCLASS64;
    header->e_ident[EI_DATA] = ELFDATA2LSB;
    header->e_machine = EM_X86_64;
    header->e_type = ET_EXEC;
    header->e_version = EV_CURRENT;
    header->e_ehsize = sizeof(*header);
    header->e_phoff = sizeof(*header);
    header->e_phentsize = sizeof(Elf64_Phdr);
    header->e_phnum = 4;
    Elf64_Phdr *loads = (void *)(data + header->e_phoff);
    loads[0] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R,
        .p_offset = 0, .p_vaddr = 0x400000,
        .p_filesz = 0x400, .p_memsz = 0x1000, .p_align = 0x1000};
    loads[1] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R | PF_X,
        .p_offset = 0x400, .p_vaddr = 0x402000,
        .p_filesz = 0x180, .p_memsz = 0x180, .p_align = 0x1000};
    loads[2] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R,
        .p_offset = 0x600, .p_vaddr = 0x403000,
        .p_filesz = 0x80, .p_memsz = 0x80, .p_align = 0x1000};
    loads[3] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R | PF_X,
        .p_offset = 0x800, .p_vaddr = 0x404000,
        .p_filesz = 0x200, .p_memsz = 0x200, .p_align = 0x1000};
}

static void wait_ok(pid_t child)
{
    int status;
    g_assert_cmpint(waitpid(child, &status, 0), ==, child);
    g_assert_true(WIFEXITED(status));
    g_assert_cmpint(WEXITSTATUS(status), ==, 0);
}

static pid_t start_service(const LatcdConfig *config)
{
    pid_t child = fork();
    g_assert_cmpint(child, >=, 0);
    if (!child) _exit(run_service(config));
    for (unsigned i = 0; i < 500 && access(config->socket_path, F_OK); i++)
        g_usleep(10000);
    g_assert_cmpint(access(config->socket_path, F_OK), ==, 0);
    return child;
}

static LatcdResponseV2 operation(const LatcdConfig *config, int source, int snapshot,
                                 uint64_t capacity, uint32_t opcode)
{
    int socket_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    g_assert_cmpint(socket_fd, >=, 0);
    struct timeval timeout = { .tv_sec = 5 };
    g_assert_cmpint(setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), ==, 0);
    struct sockaddr_un address;
    int directory;
    char error[256];
    g_assert_cmpint(latcd_socket_address(config->socket_path, &address, &directory,
                                       error, sizeof(error)), ==, 0);
    g_assert_cmpint(connect(socket_fd, (void *)&address, sizeof(address)), ==, 0);
    if (directory >= 0) close(directory);
    LatcdRequestV2 sent = {
        .magic = LATCD_REQUEST_MAGIC, .version = LATCD_PROTOCOL_VERSION,
        .size = sizeof(sent), .operation = opcode,
        .request_id = 17, .sequence = capacity,
    };
    g_assert_cmpint(latcd_send_request(socket_fd, source, snapshot, &sent,
                                      error, sizeof(error)), ==, 0);
    LatcdResponseV2 response;
    g_assert_cmpint(latcd_receive_response(socket_fd, &response, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(response.request_id, ==, 17);
    close(socket_fd);
    return response;
}

static LatcdResponseV2 request(const LatcdConfig *config, int source, int snapshot,
                                uint64_t capacity)
{
    return operation(config, source, snapshot, capacity, LATCD_OP_REGISTER_JOURNAL);
}

static void check_receipt(int stream, const LatKeyJournalIdentity *identity, size_t count)
{
    int fd = openat(stream, "received.tbset", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(fd, >=, 0);
    LatTbKeySet set;
    char error[256];
    g_assert_cmpint(lat_tb_key_set_read_fd(fd, identity->source_sha256, &set,
                                         error, sizeof(error)), ==, 0);
    close(fd);
    g_assert_cmpuint(set.count, ==, count);
    g_assert_cmpuint(set.sequence, ==, 0);
    g_assert_true(lat_tb_key_set_contains(&set, 16, 3));
    if (count >= 2) g_assert_true(lat_tb_key_set_contains(&set, 24, 3));
    if (count >= 3) g_assert_true(lat_tb_key_set_contains(&set, 32, 3));
    lat_tb_key_set_destroy(&set);
}

static void remove_tree(const char *path)
{
    GDir *directory = g_dir_open(path, 0, NULL);

    if (directory) {
        const char *name;
        while ((name = g_dir_read_name(directory))) {
            char *child = g_build_filename(path, name, NULL);
            if (g_file_test(child, G_FILE_TEST_IS_DIR)) remove_tree(child);
            else g_assert_cmpint(unlink(child), ==, 0);
            g_free(child);
        }
        g_dir_close(directory);
    }
    g_assert_cmpint(rmdir(path), ==, 0);
}

static void check_collection(const LatcdConfig *config, int stream,
                              const LatKeyJournalIdentity *identity)
{
    char error[256];
    for (unsigned i = 0; i < 500; i++) {
        struct stat receipt;
        if (!fstatat(stream, "received.tbset", &receipt, AT_SYMLINK_NOFOLLOW))
            break;
        g_assert_cmpint(errno, ==, ENOENT);
        g_usleep(10000);
    }
    check_receipt(stream, identity, 1);
    LatKeyJournal writer;
    g_assert_cmpint(lat_key_journal_open_at(stream, "keys", identity, true,
                                           &writer, error, sizeof(error)), ==, 0);
    LatTbKey key = { .guest_rva = 24, .flags = 3 };
    uint64_t slot;
    g_assert_cmpint(lat_key_journal_append(&writer, &key, &slot, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(slot, ==, 2);
    LatcdResponseV2 response = operation(config, -1, -1, 0, LATCD_OP_COLLECT_JOURNALS);
    g_assert_cmpint(response.status, ==, LATCD_STATUS_OK);
    g_assert_cmpuint(response.accepted_sequence, >, 0);
    g_assert_cmpuint(response.published_sequence, <=, response.accepted_sequence);
    uint64_t first_accepted = response.accepted_sequence;
    check_receipt(stream, identity, 2);
    struct stat before, after;
    g_assert_cmpint(fstatat(stream, "received.tbset", &before, AT_SYMLINK_NOFOLLOW), ==, 0);
    response = operation(config, -1, -1, 0, LATCD_OP_COLLECT_JOURNALS);
    g_assert_cmpint(response.status, ==, LATCD_STATUS_OK);
    g_assert_cmpuint(response.accepted_sequence, >=, first_accepted);
    g_assert_cmpint(fstatat(stream, "received.tbset", &after, AT_SYMLINK_NOFOLLOW), ==, 0);
    g_assert_cmpuint(before.st_ino, ==, after.st_ino);
    /* Reject non-executable loads, holes, exclusive ends and absolute VAs. */
    key.guest_rva = UINT64_MAX;
    g_assert_cmpint(lat_key_journal_append(&writer, &key, &slot, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(slot, ==, 3);
    const uint64_t invalid[] = { UINT64_MAX, 64, 127, 128, 191, 192, 255,
                                 320, 0x400010 };
    for (size_t i = 0; i < G_N_ELEMENTS(invalid); i++) {
        g_assert_cmpint(pwrite(writer.fd, &invalid[i], sizeof(invalid[i]),
                              192 + slot * 32 + 8), ==, sizeof(invalid[i]));
        response = operation(config, -1, -1, 0, LATCD_OP_COLLECT_JOURNALS);
        g_assert_cmpint(response.status, !=, LATCD_STATUS_OK);
        check_receipt(stream, identity, 2);
        g_assert_cmpint(fstatat(stream, "received.tbset", &after,
                               AT_SYMLINK_NOFOLLOW), ==, 0);
        g_assert_cmpuint(before.st_ino, ==, after.st_ino);
    }
    uint64_t restored = 32;
    g_assert_cmpint(pwrite(writer.fd, &restored, sizeof(restored), 192 + slot * 32 + 8), ==, sizeof(restored));
    /* Loss of a previously received key is corruption, not a smaller update. */
    uint64_t state = 1;
    g_assert_cmpint(pwrite(writer.fd, &state, sizeof(state), 192 + 32), ==, sizeof(state));
    response = operation(config, -1, -1, 0, LATCD_OP_COLLECT_JOURNALS);
    g_assert_cmpint(response.status, !=, LATCD_STATUS_OK);
    check_receipt(stream, identity, 2);
    state = 3;
    g_assert_cmpint(pwrite(writer.fd, &state, sizeof(state), 192 + 32), ==, sizeof(state));
    response = operation(config, -1, -1, 0, LATCD_OP_COLLECT_JOURNALS);
    g_assert_cmpint(response.status, ==, LATCD_STATUS_OK);
    check_receipt(stream, identity, 3);
    lat_key_journal_close(&writer);
}

static void remove_stream(int root, const char *name)
{
    int stream = openat(root, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(stream, >=, 0);
    const char *names[] = { "source", "keys", "config", "registration" };
    for (size_t i = 0; i < G_N_ELEMENTS(names); i++)
        g_assert_cmpint(unlinkat(stream, names[i], 0), ==, 0);
    close(stream);
    g_assert_cmpint(unlinkat(root, name, AT_REMOVEDIR), ==, 0);
}

static void check_limits(const char *parent, const char *snapshot,
                          const LatKeyJournalIdentity *identity, int config_fd,
                          size_t config_size)
{
    char *cache = g_build_filename(parent, "limit-cache", NULL);
    g_assert_cmpint(mkdir(cache, 0700), ==, 0);
    char error[256], stream[33], first[33];
    struct stat st;
    g_assert_cmpint(stat(snapshot, &st), ==, 0);
    uint64_t per_stream = 160 + config_size + 192 + 2 * 32 +
                          2 * (64 + 2 * sizeof(LatTbKey)) + st.st_size;
    uint64_t quota = 2 * per_stream - 1;
    g_assert_cmpint(latcd_journal_register(cache, snapshot, identity->source_sha256,
        identity->build_sha256, identity->codegen_sha256, config_fd, 2, quota,
        first, error, sizeof(error)), ==, 0);
    g_assert_cmpint(latcd_journal_register(cache, snapshot, identity->source_sha256,
        identity->build_sha256, identity->codegen_sha256, config_fd, 2, quota,
        stream, error, sizeof(error)), ==, -1);
    g_assert_cmpint(stream[0], ==, 0);
    unsigned recovered;
    g_assert_cmpint(latcd_journal_recover(cache, identity->build_sha256,
        identity->codegen_sha256, quota, &recovered, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(recovered, ==, 1);
    for (unsigned i = 1; i < LATCD_JOURNAL_MAX_STREAMS; i++)
        g_assert_cmpint(latcd_journal_register(cache, snapshot, identity->source_sha256,
            identity->build_sha256, identity->codegen_sha256, config_fd, 2, 1048576,
            stream, error, sizeof(error)), ==, 0);
    g_assert_cmpint(latcd_journal_register(cache, snapshot, identity->source_sha256,
        identity->build_sha256, identity->codegen_sha256, config_fd, 2, 1048576,
        stream, error, sizeof(error)), ==, -1);
    g_assert_cmpint(stream[0], ==, 0);
    g_assert_cmpint(latcd_journal_recover(cache, identity->build_sha256,
        identity->codegen_sha256, 1048576, &recovered, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(recovered, ==, LATCD_JOURNAL_MAX_STREAMS);
    char *root_path = g_build_filename(cache, ".journals", NULL);
    int root = open(root_path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(root, >=, 0);
    GDir *entries = g_dir_open(root_path, 0, NULL);
    g_assert_nonnull(entries);
    const char *name;
    while ((name = g_dir_read_name(entries))) remove_stream(root, name);
    g_dir_close(entries);
    close(root);
    g_assert_cmpint(rmdir(root_path), ==, 0);
    g_assert_cmpint(rmdir(cache), ==, 0);
    g_free(root_path); g_free(cache);
}

static void check_content_binding(const char *cache, int stream,
                                   const uint8_t build[32], const uint8_t codegen[32],
                                   const char *name, off_t offset)
{
    char error[256];
    unsigned recovered;
    g_assert_cmpint(fchmodat(stream, name, 0600, 0), ==, 0);
    int fd = openat(stream, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(fd, >=, 0);
    uint8_t original;
    g_assert_cmpint(pread(fd, &original, 1, offset), ==, 1);
    uint8_t changed = original ^ 1;
    g_assert_cmpint(pwrite(fd, &changed, 1, offset), ==, 1);
    g_assert_cmpint(fchmod(fd, 0400), ==, 0);
    g_assert_cmpint(latcd_journal_recover(cache, build, codegen, 1048576,
        &recovered, error, sizeof(error)), ==, -1);
    g_assert_cmpint(pwrite(fd, &original, 1, offset), ==, 1);
    close(fd);
    g_assert_cmpint(latcd_journal_recover(cache, build, codegen, 1048576,
        &recovered, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(recovered, ==, 1);
}

static void check_registration_clients(const LatcdConfig *config, int source,
                                        int snapshot, const LatKeyJournalIdentity *identity)
{
    char error[256], epoch[33];
    char *canonical = realpath(config->cache_dir, NULL);
    g_assert_nonnull(canonical);
    uint8_t cache_digest[32];
    GChecksum *hash = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(hash, (void *)canonical, strlen(canonical));
    gsize size = sizeof(cache_digest);
    g_checksum_get_digest(hash, cache_digest, &size);
    g_checksum_free(hash);
    free(canonical);
    int channel = latcd_client_open_channel(config->socket_path, LATC_BUILD_ID,
        cache_digest, error, sizeof(error));
    if (channel < 0) g_test_message("channel hello failed: %s", error);
    g_assert_cmpint(channel, >=, 0);
    for (unsigned mode = 0; mode < 2; mode++) {
        if (!mode) {
            g_assert_cmpint(latcd_client_register_journal(config->socket_path,
                source, snapshot, identity->source_sha256, 2, 91, epoch,
                error, sizeof(error)), ==, 0);
        } else {
            char *hidden = g_strconcat(config->socket_path, ".hidden", NULL);
            g_assert_cmpint(rename(config->socket_path, hidden), ==, 0);
            g_assert_cmpint(access(config->socket_path, F_OK), ==, -1);
            int ready[2];
            g_assert_cmpint(pipe(ready), ==, 0);
            pid_t child = fork();
            g_assert_cmpint(child, >=, 0);
            if (!child) {
                close(ready[0]);
                g_assert_cmpint(latcd_client_channel_register_journal(channel,
                    source, snapshot, identity->source_sha256, 2, 92, epoch,
                    error, sizeof(error)), ==, 0);
                g_assert_cmpint(write(ready[1], epoch, sizeof(epoch)), ==, sizeof(epoch));
                close(ready[1]);
                close(channel);
                _exit(0);
            }
            close(ready[1]);
            g_assert_cmpint(read(ready[0], epoch, sizeof(epoch)), ==, sizeof(epoch));
            close(ready[0]);
            wait_ok(child);
            g_assert_cmpint(rename(hidden, config->socket_path), ==, 0);
            g_free(hidden);
        }
        char *root_path = g_build_filename(config->cache_dir, ".journals", NULL);
        int root = open(root_path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        int stream = openat(root, epoch, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        g_assert_cmpint(stream, >=, 0);
        LatKeyJournalIdentity bound = *identity;
        for (size_t i = 0; i < 16; i++)
            bound.epoch[i] = (g_ascii_xdigit_value(epoch[2 * i]) << 4) |
                             g_ascii_xdigit_value(epoch[2 * i + 1]);
        LatKeyJournal journal;
        g_assert_cmpint(lat_key_journal_open_at(stream, "keys", &bound, true,
            &journal, error, sizeof(error)), ==, 0);
        LatTbKey key = {.guest_rva = 16, .flags = 3};
        g_assert_cmpint(lat_key_journal_append(&journal, &key, NULL,
            error, sizeof(error)), ==, 0);
        lat_key_journal_close(&journal);
        g_assert_cmpint(operation(config, -1, -1, 0, LATCD_OP_COLLECT_JOURNALS).status,
                       ==, LATCD_STATUS_OK);
        check_receipt(stream, &bound, 1);
        g_assert_cmpint(unlinkat(stream, "received.tbset", 0), ==, 0);
        close(stream);
        remove_stream(root, epoch);
        close(root);
        g_free(root_path);
    }
    close(channel);
}

static void check_directory_capability(const LatcdConfig *config, int source,
    int snapshot, const LatKeyJournalIdentity *identity)
{
    char error[256], epoch[33];
    uint8_t cache_digest[32];
    char *canonical = realpath(config->cache_dir, NULL);
    g_assert_nonnull(canonical);
    GChecksum *hash = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(hash, (void *)canonical, strlen(canonical));
    gsize digest_size = sizeof(cache_digest);
    g_checksum_get_digest(hash, cache_digest, &digest_size);
    g_checksum_free(hash);
    free(canonical);
    int channel = latcd_client_open_channel(config->socket_path, LATC_BUILD_ID,
        cache_digest, error, sizeof(error));
    g_assert_cmpint(channel, >=, 0);
    for (unsigned mode = 0; mode < 2; mode++) {
        int stream = -1;
        int result = mode ? latcd_client_channel_register_journal_capability(channel,
            source, snapshot, identity->source_sha256, 4, 111, epoch, &stream, error, sizeof(error)) :
            latcd_client_register_journal_capability(config->socket_path, source,
            snapshot, identity->source_sha256, 4, 110, epoch, &stream, error, sizeof(error));
        g_assert_cmpint(result, ==, 0);
        g_assert_cmpint(stream, >=, 0);
        g_assert_true(fcntl(stream, F_GETFD) & FD_CLOEXEC);
        LatKeyJournalIdentity bound = *identity;
        for (unsigned i = 0; i < 16; i++)
            bound.epoch[i] = (g_ascii_xdigit_value(epoch[2 * i]) << 4) |
                             g_ascii_xdigit_value(epoch[2 * i + 1]);
        uint64_t journal_id = 0;
        for (unsigned i = 0; i < 8; i++)
            journal_id |= (uint64_t)bound.epoch[i] << (8 * i);
        g_assert_cmpint(latcd_client_append_journal(config->socket_path,
            source, snapshot, identity->source_sha256,
            journal_id ^ UINT64_C(1), 31, error, sizeof(error)), ==, -1);
        g_assert_cmpint(latcd_client_append_journal(config->socket_path,
            snapshot, snapshot, identity->source_sha256,
            journal_id, 31, error, sizeof(error)), ==, -1);
        g_assert_cmpint(latcd_client_append_journal(config->socket_path,
            source, source, identity->source_sha256,
            journal_id, 31, error, sizeof(error)), ==, -1);
        result = mode ? latcd_client_channel_append_journal(channel, source,
            snapshot, identity->source_sha256, journal_id, 32, error, sizeof(error)) :
            latcd_client_append_journal(config->socket_path, source, snapshot,
            identity->source_sha256, journal_id, 32, error, sizeof(error));
        if (result) g_error("journal append mode=%u failed: %s", mode, error);
        g_assert_cmpint(result, ==, 0);
        LatKeyJournal writer;
        g_assert_cmpint(lat_key_journal_open_at(stream, "keys", &bound, true,
            &writer, error, sizeof(error)), ==, 0);
        LatTbKey key = {.guest_rva = 16, .flags = 3};
        g_assert_cmpint(lat_key_journal_append(&writer, &key, NULL, error, sizeof(error)), ==, 0);
        char *root = g_build_filename(config->cache_dir, ".journals", NULL);
        char *hidden = g_strconcat(root, ".hidden", NULL);
        g_assert_cmpint(rename(root, hidden), ==, 0);
        int ready[2];
        g_assert_cmpint(pipe(ready), ==, 0);
        pid_t child = fork();
        g_assert_cmpint(child, >=, 0);
        if (!child) {
            close(ready[0]);
            /* An inherited view is invalid, even though it still has an fd. */
            key.guest_rva = 24;
            g_assert_cmpint(lat_key_journal_append(&writer, &key, NULL, error, sizeof(error)), ==, -1);
            lat_key_journal_close(&writer);
            g_assert_cmpint(access(root, F_OK), ==, -1);
            g_assert_cmpint(lat_key_journal_open_at(stream, "keys", &bound, true,
                &writer, error, sizeof(error)), ==, 0);
            g_assert_cmpint(lat_key_journal_append(&writer, &key, NULL, error, sizeof(error)), ==, 0);
            g_assert_cmpint(write(ready[1], "x", 1), ==, 1);
            for (;;) pause();
        }
        close(ready[1]);
        char byte;
        g_assert_cmpint(read(ready[0], &byte, 1), ==, 1);
        close(ready[0]);
        g_assert_cmpint(kill(child, SIGKILL), ==, 0);
        int status;
        g_assert_cmpint(waitpid(child, &status, 0), ==, child);
        g_assert_true(WIFSIGNALED(status));
        g_assert_cmpint(WTERMSIG(status), ==, SIGKILL);
        g_assert_cmpint(rename(hidden, root), ==, 0);
        g_assert_cmpint(operation(config, -1, -1, 0, LATCD_OP_COLLECT_JOURNALS).status,
                       ==, LATCD_STATUS_OK);
        check_receipt(stream, &bound, 3);
        lat_key_journal_close(&writer);
        g_assert_cmpint(unlinkat(stream, "received.tbset", 0), ==, 0);
        close(stream);
        int root_fd = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        g_assert_cmpint(root_fd, >=, 0);
        remove_stream(root_fd, epoch);
        close(root_fd);
        g_free(root);
        g_free(hidden);
    }
    close(channel);
}

static void reject_receipt(const char *cache, int stream,
                            const LatKeyJournalIdentity *identity)
{
    char error[256];
    unsigned count;
    uint64_t received;
    struct stat before, after;
    uint8_t keys_before[320], keys_after[320];
    int fd = openat(stream, "keys", O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(pread(fd, keys_before, sizeof(keys_before), 0), ==, sizeof(keys_before));
    g_assert_cmpint(fstatat(stream, "received.tbset", &before, AT_SYMLINK_NOFOLLOW), ==, 0);
    g_assert_cmpint(latcd_journal_recover(cache, identity->build_sha256,
        identity->codegen_sha256, 1048576, &count, error, sizeof(error)), ==, -1);
    g_assert_cmpint(latcd_journal_collect(cache, identity->build_sha256,
        identity->codegen_sha256, 1048576, &count, &received, NULL, error, sizeof(error)), ==, -1);
    g_assert_cmpint(fstatat(stream, "received.tbset", &after, AT_SYMLINK_NOFOLLOW), ==, 0);
    g_assert_cmpuint(before.st_ino, ==, after.st_ino);
    g_assert_cmpint(before.st_size, ==, after.st_size);
    g_assert_cmpint(pread(fd, keys_after, sizeof(keys_after), 0), ==, sizeof(keys_after));
    g_assert_cmpmem(keys_before, sizeof(keys_before), keys_after, sizeof(keys_after));
    close(fd);
}

static void check_bad_receipts(const char *cache, int stream,
                                const LatKeyJournalIdentity *identity)
{
    g_assert_cmpint(fchmodat(stream, "received.tbset", 0600, 0), ==, 0);
    reject_receipt(cache, stream, identity);
    int fd = openat(stream, "received.tbset", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(fchmod(fd, 0400), ==, 0);
    /* Source SHA, sequence, semantic flags, RVA and declared record count. */
    const off_t offsets[] = {16, 56, 72, 64, 48};
    for (size_t i = 0; i < G_N_ELEMENTS(offsets); i++) {
        uint8_t original;
        g_assert_cmpint(pread(fd, &original, 1, offsets[i]), ==, 1);
        uint8_t changed = original ^ (offsets[i] == 64 ? 64 : 1);
        g_assert_cmpint(pwrite(fd, &changed, 1, offsets[i]), ==, 1);
        reject_receipt(cache, stream, identity);
        g_assert_cmpint(pwrite(fd, &original, 1, offsets[i]), ==, 1);
        check_receipt(stream, identity, 3);
    }
    uint8_t tail;
    struct stat st;
    g_assert_cmpint(fstat(fd, &st), ==, 0);
    g_assert_cmpint(pread(fd, &tail, 1, st.st_size - 1), ==, 1);
    g_assert_cmpint(ftruncate(fd, st.st_size - 1), ==, 0);
    reject_receipt(cache, stream, identity);
    g_assert_cmpint(pwrite(fd, &tail, 1, st.st_size - 1), ==, 1);
    close(fd);
    g_assert_cmpint(linkat(stream, "received.tbset", stream, "receipt-link", 0), ==, 0);
    reject_receipt(cache, stream, identity);
    g_assert_cmpint(unlinkat(stream, "receipt-link", 0), ==, 0);
    check_receipt(stream, identity, 3);
}

static void check_range_edges(const char *parent, const char *source,
                               const LatKeyJournalIdentity *identity, int config)
{
    char *cache = g_build_filename(parent, "edge-cache", NULL);
    g_assert_cmpint(mkdir(cache, 0700), ==, 0);
    char name[33], error[256];
    g_assert_cmpint(latcd_journal_register(cache, source, identity->source_sha256,
        identity->build_sha256, identity->codegen_sha256, config, 8, 1048576,
        name, error, sizeof(error)), ==, 0);
    char *root = g_build_filename(cache, ".journals", NULL);
    int root_fd = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    int stream = openat(root_fd, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(stream, >=, 0);
    LatKeyJournalIdentity bound = *identity;
    for (size_t i = 0; i < 16; i++)
        bound.epoch[i] = (g_ascii_xdigit_value(name[2 * i]) << 4) |
                         g_ascii_xdigit_value(name[2 * i + 1]);
    LatKeyJournal journal;
    g_assert_cmpint(lat_key_journal_open_at(stream, "keys", &bound, true,
        &journal, error, sizeof(error)), ==, 0);
    const uint64_t submitted[] = {319, 0, 63, 0, 256, 319};
    const uint64_t edges[] = {0, 63, 256, 319};
    for (size_t i = 0; i < G_N_ELEMENTS(submitted); i++) {
        LatTbKey key = {.guest_rva = submitted[i], .flags = 3};
        g_assert_cmpint(lat_key_journal_append(&journal, &key, NULL,
            error, sizeof(error)), ==, 0);
    }
    unsigned count;
    uint64_t received;
    g_assert_cmpint(latcd_journal_collect(cache, bound.build_sha256,
        bound.codegen_sha256, 1048576, &count, &received, NULL, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(count, ==, 1);
    g_assert_cmpuint(received, ==, G_N_ELEMENTS(edges));
    int fd = openat(stream, "received.tbset", O_RDONLY | O_CLOEXEC);
    LatTbKeySet set;
    g_assert_cmpint(lat_tb_key_set_read_fd(fd, bound.source_sha256, &set,
        error, sizeof(error)), ==, 0);
    g_assert_cmpuint(set.count, ==, G_N_ELEMENTS(edges));
    for (size_t i = 0; i < G_N_ELEMENTS(edges); i++)
        g_assert_true(lat_tb_key_set_contains(&set, edges[i], 3));
    lat_tb_key_set_destroy(&set);
    close(fd);
    struct stat before, after;
    g_assert_cmpint(fstatat(stream, "received.tbset", &before, AT_SYMLINK_NOFOLLOW), ==, 0);
    LatTbKey duplicate = {.guest_rva = 63, .flags = 3};
    g_assert_cmpint(lat_key_journal_append(&journal, &duplicate, NULL,
        error, sizeof(error)), ==, 0);
    lat_key_journal_close(&journal);
    g_assert_cmpint(latcd_journal_collect(cache, bound.build_sha256,
        bound.codegen_sha256, 1048576, &count, &received, NULL, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(received, ==, G_N_ELEMENTS(edges));
    g_assert_cmpint(fstatat(stream, "received.tbset", &after, AT_SYMLINK_NOFOLLOW), ==, 0);
    g_assert_cmpuint(before.st_ino, ==, after.st_ino);
    g_assert_cmpint(unlinkat(stream, "received.tbset", 0), ==, 0);
    close(stream);
    remove_stream(root_fd, name);
    close(root_fd);
    g_assert_cmpint(rmdir(root), ==, 0);
    g_assert_cmpint(rmdir(cache), ==, 0);
    g_free(root); g_free(cache);
}

static void check_packed_registration(const char *parent, const char *source,
                                      const LatKeyJournalIdentity *identity, int config)
{
    g_autofree char *cache = g_build_filename(parent, "packed-cache", NULL);
    g_assert_cmpint(mkdir(cache, 0700), ==, 0);
    int input = open(source, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(input, >=, 0);
    LatKeyJournalIdentity bound;
    char name[33], error[256];
    int keys;
    uint64_t quota = 1048576;
    for (unsigned i = 0; i < 2; i++) {
        g_assert_cmpint(latcd_journal_register_bitmap_source(cache, input, source,
            identity->source_sha256, identity->build_sha256, identity->codegen_sha256,
            config, 320, quota, &bound, name, &keys, error, sizeof(error)), ==, 0);
        close(keys);
    }
    close(input);

    unsigned count;
    g_assert_cmpint(latcd_journal_recover(cache, bound.build_sha256, bound.codegen_sha256,
        quota, &count, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(count, ==, 1);
    g_autofree char *stream = g_build_filename(cache, ".journals", name, NULL);
    int fd = open(stream, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(fd, >=, 0);
    LatKeyBitmap bitmap;
    uint8_t source_sha[32];
    bool packed;
    g_assert_cmpint(latcd_journal_map_bitmap(fd, name, bound.build_sha256,
        bound.codegen_sha256, bound.config_sha256, &bitmap, source_sha,
        &packed, error, sizeof(error)), ==, 0);
    g_assert_true(packed);
    g_assert_cmpmem(source_sha, sizeof(source_sha), identity->source_sha256, 32);
    lat_key_bitmap_close(&bitmap);
    close(fd);

    g_autofree char *path = g_build_filename(stream, "registration", NULL);
    g_autofree char *bytes = NULL;
    gsize size;
    g_assert_true(g_file_get_contents(path, &bytes, &size, NULL));
    size_t sizes[] = {160, 164, size};
    for (size_t i = 0; i < G_N_ELEMENTS(sizes); i++) {
        if (sizes[i] == size) memset(bytes + 160, 0xff, 4);
        g_assert_true(g_file_set_contents(path, bytes, sizes[i], NULL));
        g_assert_cmpint(chmod(path, 0400), ==, 0);
        g_assert_cmpint(latcd_journal_recover(cache, bound.build_sha256,
            bound.codegen_sha256, quota, &count, error, sizeof(error)), ==, -1);
    }
    remove_tree(cache);
}

static void check_bitmap_inventory(const char *parent, const char *source,
                                   const LatKeyJournalIdentity *identity, int config)
{
    g_autofree char *cache = g_build_filename(parent, "bitmap-inventory", NULL);
    g_autofree char *snapshot = g_build_filename(parent, "bitmap-snapshot", NULL);
    g_autofree char *input = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(source, &input, &length, NULL));
    input = g_realloc(input, length + sizeof(uint32_t));
    g_assert_cmpint(mkdir(cache, 0700), ==, 0);
    const uint64_t max_bytes = 16 * 1048576;
    char error[256], name[33];
    for (uint32_t i = 0; i < 174; i++) {
        memcpy(input + length, &i, sizeof(i));
        g_assert_true(g_file_set_contents(snapshot, input, length + sizeof(i), NULL));
        g_autofree char *hex = lat_file_digest_hex((uint8_t *)input, length + sizeof(i));
        uint8_t digest[32];
        g_assert_cmpint(hex_digest(hex, digest), ==, 0);
        int fd;
        g_assert_cmpint(latcd_journal_register_bitmap(cache, snapshot, digest,
            identity->build_sha256, identity->codegen_sha256, config, 320, max_bytes,
            name, &fd, error, sizeof(error)), ==, 0);
        g_assert_cmpint(close(fd), ==, 0);
        g_assert_cmpint(unlink(snapshot), ==, 0);
    }
    g_autofree char *orphan = g_build_filename(cache, ".journals", ".staging", "abandoned", NULL);
    g_assert_cmpint(mkdir(orphan, 0700), ==, 0);
    unsigned count;
    g_assert_cmpint(latcd_journal_recover(cache, identity->build_sha256,
        identity->codegen_sha256, max_bytes, &count, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(count, ==, 174);
    remove_tree(cache);
}

static void check_configured_elf_recovery(const char *parent, bool bitmap)
{
    g_autofree char *cache = g_build_filename(parent, "elf-cache", NULL);
    g_autofree char *socket_path = g_build_filename(parent, "elf-socket", NULL);
    g_autofree char *path = g_build_filename(parent, "fixture.elf", NULL);
    uint8_t elf[ELF_FIXTURE_SIZE];
    build_elf_fixture(elf);
    g_assert_true(g_file_set_contents(path, (const char *)elf, sizeof(elf), NULL));
    int source = open(path, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(source, >=, 0);
    LatcdConfig config = {
        .cache_dir = cache, .socket_path = socket_path, .workers = 1,
        .flush_only = true, .max_input = sizeof(elf), .max_jobs = 8,
        .max_queue_bytes = 2 * sizeof(elf), .max_negative = 8,
        .max_cache_bytes = 1048576, .compiler = "/bin/false",
        .runner = "/bin/false", .runtime_dir = "/usr/lib", .cpu_seconds = 5,
    };
    char error[256];
    LatTranslationConfig captured;
    g_assert_cmpint(lat_translation_config_init(&captured, LATC_BUILD_ID,
        LAT_CONFIG_ABI_X86_64, 1, error, sizeof(error)), ==, 0);
    captured.values[LAT_CONFIG_PARALLEL] = 1;
    captured.compatibility_complete = true;
    GBytes *bytes;
    g_assert_cmpint(lat_translation_config_encode(&captured, &bytes,
        error, sizeof(error)), ==, 0);
    int configuration = memfd_create("elf-journal-config", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    g_assert_cmpint(configuration, >=, 0);
    gsize size;
    const void *data = g_bytes_get_data(bytes, &size);
    g_assert_cmpint(write(configuration, data, size), ==, size);
    g_assert_cmpint(fcntl(configuration, F_ADD_SEALS,
        F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL), ==, 0);
    pid_t daemon = start_service(&config);
    LatcdResponseV2 registered;
    LatKeyJournalIdentity bound = {0};
    LatKeyBitmap mapping = {0};
    const uint64_t span = 0x4201;
    if (bitmap) {
        char *snapshot = NULL;
        g_autofree char *tmp = g_build_filename(cache, ".tmp", NULL);
        response_init(&registered, 17);
        g_assert_cmpint(snapshot_source(source, tmp, config.max_input,
            &snapshot, registered.source_sha256, NULL, error, sizeof(error)), ==, 0);
        memcpy(bound.source_sha256, registered.source_sha256, 32);
        g_assert_cmpint(journal_build_id(bound.build_sha256), ==, 0);
        expected_codegen_id(bound.codegen_sha256);
        g_assert_cmpint(lat_translation_config_digest(&captured,
            bound.config_sha256, error, sizeof(error)), ==, 0);
        int fd;
        g_assert_cmpint(latcd_journal_register_bitmap(cache, snapshot, bound.source_sha256,
            bound.build_sha256, bound.codegen_sha256, configuration, span, 1,
            registered.message, &fd, error, sizeof(error)), ==, -1);
        g_assert_cmpint(fd, ==, -1);
        g_assert_cmpint(latcd_journal_register_bitmap(cache, snapshot, bound.source_sha256,
            bound.build_sha256, bound.codegen_sha256, configuration, span, config.max_cache_bytes,
            registered.message, &fd, error, sizeof(error)), ==, 0);
        g_assert_true(fcntl(fd, F_GETFD) & FD_CLOEXEC);
        char repeated[33];
        int repeated_fd;
        g_assert_cmpint(latcd_journal_register_bitmap(cache, snapshot, bound.source_sha256,
            bound.build_sha256, bound.codegen_sha256, configuration, span, config.max_cache_bytes,
            repeated, &repeated_fd, error, sizeof(error)), ==, 0);
        g_assert_cmpstr(registered.message, ==, repeated);
        struct stat a, b;
        g_assert_cmpint(fstat(fd, &a), ==, 0);
        g_assert_cmpint(fstat(repeated_fd, &b), ==, 0);
        g_assert_cmpuint(a.st_ino, ==, b.st_ino);
        g_assert_cmpint(close(repeated_fd), ==, 0);
        g_assert_cmpint(latcd_journal_register_bitmap(cache, snapshot, bound.source_sha256,
            bound.build_sha256, bound.codegen_sha256, configuration, span + 1, config.max_cache_bytes,
            repeated, &repeated_fd, error, sizeof(error)), ==, -1);
        g_assert_cmpint(repeated_fd, ==, -1);
        g_assert_cmpint(unlink(snapshot), ==, 0);
        g_free(snapshot);
        g_assert_cmpint(strlen(registered.message), ==, 32);
        for (size_t i = 0; i < sizeof(bound.epoch); i++) {
            bound.epoch[i] = (g_ascii_xdigit_value(registered.message[2 * i]) << 4) |
                             g_ascii_xdigit_value(registered.message[2 * i + 1]);
        }
        g_assert_cmpint(lat_key_bitmap_map(fd, span, &bound, &mapping,
            error, sizeof(error)), ==, 0);
        g_assert_cmpint(close(fd), ==, 0);
        g_assert_cmpint(kill(daemon, SIGKILL), ==, 0);
        int status;
        g_assert_cmpint(waitpid(daemon, &status, 0), ==, daemon);
        g_assert_true(WIFSIGNALED(status));
        g_assert_cmpint(WTERMSIG(status), ==, SIGKILL);
        g_assert_cmpint(unlink(socket_path), ==, 0);
        LatTbKey first = { .guest_rva = 0x2000, .flags = 3 };
        g_assert_cmpint(lat_key_bitmap_commit(&mapping, &first), ==, 1);
    } else {
        registered = request(&config, source, configuration, 4);
        g_assert_cmpint(registered.status, ==, LATCD_STATUS_OK);
        g_assert_cmpuint(strlen(registered.message), ==, 32);
    }
    uint64_t epoch = 0;
    for (size_t i = 0; i < 8; i++) {
        int high = g_ascii_xdigit_value(registered.message[2 * i]);
        int low = g_ascii_xdigit_value(registered.message[2 * i + 1]);
        epoch |= (uint64_t)((high << 4) | low) << (8 * i);
    }
    const uint64_t bad[] = {0x3000, 0x2180, 0x4200};
    for (size_t i = 0; !bitmap && i < G_N_ELEMENTS(bad); i++) {
        g_assert_cmpint(latcd_client_append_journal(socket_path, source,
            configuration, registered.source_sha256, epoch, bad[i],
            error, sizeof(error)), ==, -1);
    }
    int ready[2];
    g_assert_cmpint(pipe(ready), ==, 0);
    pid_t producer = fork();
    g_assert_cmpint(producer, >=, 0);
    if (!producer) {
        close(ready[0]);
        const uint64_t good[] = {0x2000, 0x217f, 0x41ff};
        for (size_t i = 0; i < G_N_ELEMENTS(good); i++) {
            if (bitmap) {
                LatTbKey key = { .guest_rva = good[i], .flags = 3 };
                g_assert_cmpint(lat_key_bitmap_commit(&mapping, &key), ==, i != 0);
            } else {
                g_assert_cmpint(latcd_client_append_journal(socket_path, source,
                    configuration, registered.source_sha256, epoch, good[i],
                    error, sizeof(error)), ==, 0);
            }
        }
        g_assert_cmpint(write(ready[1], "C", 1), ==, 1);
        for (;;) pause();
    }
    close(ready[1]);
    char committed;
    g_assert_cmpint(read(ready[0], &committed, 1), ==, 1);
    close(ready[0]);
    g_assert_cmpint(committed, ==, 'C');
    lat_key_bitmap_close(&mapping);
    if (bitmap) {
        daemon = start_service(&config);
        LatcdResponseV2 premature = operation(&config, -1, -1, 0, LATCD_OP_FLUSH_ALL);
        g_assert_cmpint(premature.status, ==, LATCD_STATUS_BAD_REQUEST);
        g_assert_cmpuint(premature.accepted_sequence, ==, 0);
        g_assert_nonnull(strstr(premature.message, "live producers"));
    }
    g_assert_cmpint(kill(producer, SIGKILL), ==, 0);
    int status;
    g_assert_cmpint(waitpid(producer, &status, 0), ==, producer);
    g_assert_true(WIFSIGNALED(status));
    g_assert_cmpint(WTERMSIG(status), ==, SIGKILL);
    if (!bitmap) {
        g_assert_cmpint(kill(daemon, SIGKILL), ==, 0);
        g_assert_cmpint(waitpid(daemon, &status, 0), ==, daemon);
        g_assert_true(WIFSIGNALED(status));
        g_assert_cmpint(WTERMSIG(status), ==, SIGKILL);
        g_assert_cmpint(unlink(socket_path), ==, 0);
    }
    close(source);
    g_assert_cmpint(unlink(path), ==, 0);
    if (!bitmap) daemon = start_service(&config);
    char source_hex[65];
    digest_hex(registered.source_sha256, source_hex);
    g_autofree char *canonical = g_strdup_printf("%s/.tbsets/%s.tbset",
                                                 cache, source_hex);
    g_assert_false(g_file_test(canonical, G_FILE_TEST_EXISTS));
    if (bitmap) {
        g_autofree char *keys = g_build_filename(cache, ".journals",
                                                 registered.message, "keys", NULL);
        int fd = open(keys, O_RDWR | O_CLOEXEC);
        g_assert_cmpint(fd, >=, 0);
        uint64_t corrupt = 1;
        off_t slot = lat_key_bitmap_size(bad[0] + 1) - sizeof(corrupt);
        g_assert_cmpint(pwrite(fd, &corrupt, sizeof(corrupt), slot), ==, sizeof(corrupt));
        LatcdResponseV2 rejected = operation(&config, -1, -1, 0, LATCD_OP_FLUSH_ALL);
        g_assert_cmpint(rejected.status, ==, LATCD_STATUS_BAD_REQUEST);
        g_assert_false(g_file_test(canonical, G_FILE_TEST_EXISTS));
        corrupt = 0;
        g_assert_cmpint(pwrite(fd, &corrupt, sizeof(corrupt), slot), ==, sizeof(corrupt));
        g_assert_cmpint(close(fd), ==, 0);
    }
    LatcdResponseV2 flush = operation(&config, -1, -1, 0, LATCD_OP_FLUSH_ALL);
    g_assert_cmpint(flush.status, ==, LATCD_STATUS_COMPILE_FAILED);
    g_assert_cmpuint(flush.accepted_sequence, >, 0);
    LatTbKeySet set;
    g_assert_cmpint(lat_tb_key_set_read_file(canonical, registered.source_sha256,
        &set, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(set.count, ==, 3);
    g_assert_true(lat_tb_key_set_contains(&set, 0x2000, 3));
    g_assert_true(lat_tb_key_set_contains(&set, 0x217f, 3));
    g_assert_true(lat_tb_key_set_contains(&set, 0x41ff, 3));
    lat_tb_key_set_destroy(&set);
    g_assert_cmpint(kill(daemon, SIGTERM), ==, 0);
    wait_ok(daemon);
    remove_tree(cache);
    close(configuration);
    g_bytes_unref(bytes);
}

int main(void)
{
    alarm(60);
    char *directory = g_dir_make_tmp("journal-store-XXXXXX", NULL);
    g_assert_nonnull(directory);
    char *socket_path = g_build_filename(directory, "socket", NULL);
    char *source_path = g_build_filename(directory, "original", NULL);
    char *cache = g_build_filename(directory, "cache", NULL);
    struct { Elf64_Ehdr header; Elf64_Phdr loads[3]; } elf = {0};
    memcpy(elf.header.e_ident, ELFMAG, SELFMAG);
    elf.header.e_ident[EI_CLASS] = ELFCLASS64;
    elf.header.e_ident[EI_DATA] = ELFDATA2LSB;
    elf.header.e_machine = EM_X86_64;
    elf.header.e_type = ET_EXEC;
    elf.header.e_phoff = sizeof(Elf64_Ehdr);
    elf.header.e_phentsize = sizeof(Elf64_Phdr);
    elf.header.e_phnum = G_N_ELEMENTS(elf.loads);
    for (size_t i = 0; i < G_N_ELEMENTS(elf.loads); i++) {
        elf.loads[i].p_type = PT_LOAD;
        elf.loads[i].p_flags = i == 1 ? PF_R : PF_R | PF_X;
        elf.loads[i].p_vaddr = 0x400000 + i * 128;
        elf.loads[i].p_memsz = 64;
    }
    elf.loads[0].p_filesz = 64;
    g_assert_true(g_file_set_contents(source_path, (void *)&elf, sizeof(elf), NULL));
    int source = open(source_path, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(source, >=, 0);
    LatTranslationConfig captured;
    char error[256];
    g_assert_cmpint(lat_translation_config_init(&captured, LATC_BUILD_ID,
        LAT_CONFIG_ABI_X86_64, 1, error, sizeof(error)), ==, 0);
    captured.values[LAT_CONFIG_PARALLEL] = 1;
    captured.compatibility_complete = true;
    GBytes *bytes;
    g_assert_cmpint(lat_translation_config_encode(&captured, &bytes, error, sizeof(error)), ==, 0);
    gsize size;
    const void *data = g_bytes_get_data(bytes, &size);
    int configuration = memfd_create("journal-config", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    g_assert_cmpint(configuration, >=, 0);
    g_assert_cmpint(write(configuration, data, size), ==, size);
    LatcdConfig config = {
        .socket_path = socket_path, .cache_dir = cache, .workers = 1,
        .flush_only = true, .max_input = 4096, .max_jobs = 8,
        .max_queue_bytes = 4096, .max_negative = 8, .max_cache_bytes = 1048576,
    };
    pid_t daemon = start_service(&config);
    g_assert_cmpint(request(&config, source, configuration, 2).status, !=, LATCD_STATUS_OK);
    g_assert_cmpint(fcntl(configuration, F_ADD_SEALS,
        F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL), ==, 0);
    g_assert_cmpint(request(&config, source, configuration, 0).status, !=, LATCD_STATUS_OK);
    LatcdResponseV2 registered = request(&config, source, configuration, 4);
    g_assert_cmpint(registered.status, ==, LATCD_STATUS_OK);
    g_assert_cmpuint(strlen(registered.message), ==, 32);
    g_assert_cmpuint(registered.accepted_sequence, ==, 0);
    g_assert_cmpuint(registered.published_sequence, ==, 0);
    char *stream = g_build_filename(cache, ".journals", registered.message, NULL);
    int stream_fd = open(stream, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(stream_fd, >=, 0);
    LatKeyJournalIdentity identity = {0};
    memcpy(identity.source_sha256, registered.source_sha256, 32);
    g_assert_cmpint(journal_build_id(identity.build_sha256), ==, 0);
    expected_codegen_id(identity.codegen_sha256);
    g_assert_cmpint(lat_translation_config_digest(&captured, identity.config_sha256,
                                                 error, sizeof(error)), ==, 0);
    for (size_t i = 0; i < 16; i++)
        identity.epoch[i] = (g_ascii_xdigit_value(registered.message[2 * i]) << 4) |
                            g_ascii_xdigit_value(registered.message[2 * i + 1]);
    check_registration_clients(&config, source, configuration, &identity);
    check_directory_capability(&config, source, configuration, &identity);
    int ready[2];
    g_assert_cmpint(pipe(ready), ==, 0);
    pid_t producer = fork();
    g_assert_cmpint(producer, >=, 0);
    if (!producer) {
        close(ready[0]);
        LatKeyJournal writer;
        g_assert_cmpint(lat_key_journal_open_at(stream_fd, "keys", &identity, true,
                                               &writer, error, sizeof(error)), ==, 0);
        LatTbKey key = { .guest_rva = 16, .flags = 3 };
        uint64_t abandoned;
        g_assert_cmpint(lat_key_journal_reserve(&writer, &abandoned, error, sizeof(error)), ==, 0);
        g_assert_cmpuint(abandoned, ==, 0);
        g_assert_cmpint(lat_key_journal_append(&writer, &key, NULL, error, sizeof(error)), ==, 0);
        g_assert_cmpint(write(ready[1], "C", 1), ==, 1);
        for (;;) pause();
    }
    close(ready[1]);
    char committed;
    g_assert_cmpint(read(ready[0], &committed, 1), ==, 1);
    g_assert_cmpint(committed, ==, 'C');
    close(ready[0]);
    g_assert_cmpint(kill(producer, SIGKILL), ==, 0);
    int producer_status;
    g_assert_cmpint(waitpid(producer, &producer_status, 0), ==, producer);
    g_assert_true(WIFSIGNALED(producer_status));
    g_assert_cmpint(WTERMSIG(producer_status), ==, SIGKILL);
    /* The original source can disappear; recovery must use daemon-owned bytes. */
    close(source);
    g_assert_cmpint(unlink(source_path), ==, 0);
    g_assert_cmpint(kill(daemon, SIGKILL), ==, 0);
    int daemon_status;
    g_assert_cmpint(waitpid(daemon, &daemon_status, 0), ==, daemon);
    g_assert_true(WIFSIGNALED(daemon_status));
    g_assert_cmpint(WTERMSIG(daemon_status), ==, SIGKILL);
    g_assert_cmpint(unlink(socket_path), ==, 0);
    uint8_t build[32], codegen[32];
    g_assert_cmpint(journal_build_id(build), ==, 0);
    expected_codegen_id(codegen);
    unsigned recovered;
    char *root = g_build_filename(cache, ".journals", NULL);
    g_assert_cmpint(chmod(root, 0755), ==, 0);
    errno = ENOENT;
    g_assert_cmpint(latcd_journal_recover(cache, build, codegen, config.max_cache_bytes,
                                         &recovered, error, sizeof(error)), ==, -1);
    g_assert_cmpint(chmod(root, 0700), ==, 0);
    g_assert_cmpint(latcd_journal_recover(cache, build, codegen, config.max_cache_bytes,
                                         &recovered, error, sizeof(error)), ==, 0);
    g_assert_cmpuint(recovered, ==, 1);
    daemon = start_service(&config);
    check_collection(&config, stream_fd, &identity);
    g_assert_cmpint(kill(daemon, SIGTERM), ==, 0);
    wait_ok(daemon);
    check_bad_receipts(cache, stream_fd, &identity);
    LatKeyJournal reader;
    g_assert_cmpint(lat_key_journal_open_at(stream_fd, "keys", &identity, false,
                                           &reader, error, sizeof(error)), ==, 0);
    LatTbKey recovered_key;
    g_assert_cmpint(lat_key_journal_read(&reader, 0, &recovered_key, error, sizeof(error)), ==, 0);
    g_assert_cmpint(lat_key_journal_read(&reader, 1, &recovered_key, error, sizeof(error)), ==, 1);
    g_assert_cmpuint(recovered_key.guest_rva, ==, 16);
    g_assert_cmpuint(recovered_key.flags, ==, 3);
    lat_key_journal_close(&reader);
    char *retained_source = g_build_filename(stream, "source", NULL);
    check_range_edges(directory, retained_source, &identity, configuration);
    check_packed_registration(directory, retained_source, &identity, configuration);
    check_limits(directory, retained_source, &identity, configuration, size);
    check_bitmap_inventory(directory, retained_source, &identity, configuration);
    g_free(retained_source);
    check_content_binding(cache, stream_fd, build, codegen, "source", 0);
    /* Byte64 is a legal value field, not a malformed configuration header. */
    check_content_binding(cache, stream_fd, build, codegen, "config", 64);
    uint8_t wrong[32]; memcpy(wrong, build, 32); wrong[0] ^= 1;
    g_assert_cmpint(latcd_journal_recover(cache, wrong, codegen, config.max_cache_bytes,
                                         &recovered, error, sizeof(error)), ==, -1);
    g_assert_cmpint(latcd_journal_recover(cache, build, codegen, 1,
                                         &recovered, error, sizeof(error)), ==, -1);
    g_assert_cmpint(fchmodat(stream_fd, "config", 0600, 0), ==, 0);
    g_assert_cmpint(latcd_journal_recover(cache, build, codegen, config.max_cache_bytes,
                                         &recovered, error, sizeof(error)), ==, -1);
    g_assert_cmpint(fchmodat(stream_fd, "config", 0400, 0), ==, 0);
    int journal = openat(stream_fd, "keys", O_RDWR | O_CLOEXEC);
    g_assert_cmpint(journal, >=, 0);
    g_assert_cmpint(ftruncate(journal, 200), ==, 0);
    close(journal);
    g_assert_cmpint(latcd_journal_recover(cache, build, codegen, config.max_cache_bytes,
                                         &recovered, error, sizeof(error)), ==, -1);
    /* Corrupt recovery must fail startup rather than silently discard records. */
    daemon = fork();
    g_assert_cmpint(daemon, >=, 0);
    if (!daemon) _exit(run_service(&config));
    int status;
    g_assert_cmpint(waitpid(daemon, &status, 0), ==, daemon);
    g_assert_true(WIFEXITED(status));
    g_assert_cmpint(WEXITSTATUS(status), ==, 1);
    for (size_t i = 0; i < 4; i++) {
        const char *names[] = { "source", "keys", "config", "registration" };
        g_assert_cmpint(unlinkat(stream_fd, names[i], 0), ==, 0);
    }
    g_assert_cmpint(unlinkat(stream_fd, "received.tbset", 0), ==, 0);
    close(stream_fd);
    g_assert_cmpint(rmdir(stream), ==, 0);
    g_assert_cmpint(rmdir(root), ==, 0);
    g_free(root); g_free(stream);
    char *temporary = g_build_filename(cache, ".tmp", NULL);
    remove_tree(temporary);
    g_free(temporary);
    remove_tree(cache);
    check_configured_elf_recovery(directory, false);
    check_configured_elf_recovery(directory, true);
    g_assert_cmpint(rmdir(directory), ==, 0);
    close(configuration); g_bytes_unref(bytes);
    g_free(socket_path); g_free(source_path); g_free(cache); g_free(directory);
    puts("journal registration/receipt admission recovery: PASS");
    return 0;
}
