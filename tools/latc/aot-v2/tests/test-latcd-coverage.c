#define dlopen coverage_dlopen
#define dlsym coverage_dlsym
#define dlclose coverage_dlclose
#define rename coverage_rename
#define pread coverage_pread
#define main latcd_program_main
#include "../../latcd/main.c"
#undef main
#undef dlopen
#undef dlsym
#undef dlclose
#undef rename
#undef pread
#include <glib/gstdio.h>
#include <sys/mman.h>
#include "pe-fixture.h"

extern ssize_t pread(int fd, void *buffer, size_t count, off_t offset);
static void (*read_hook)(int fd);
static const char *hook_read_path;
ssize_t coverage_pread(int fd, void *buffer, size_t count, off_t offset)
{
    struct stat file, selected;
    if (read_hook && hook_read_path && !fstat(fd, &file) &&
        !stat(hook_read_path, &selected) && file.st_dev == selected.st_dev &&
        file.st_ino == selected.st_ino) {
        void (*hook)(int) = read_hook;
        read_hook = NULL;
        hook(fd);
    }
    return pread(fd, buffer, count, offset);
}

static const char *hook_path;
static const char *hook_contents;
static bool hook_mutate;
static void assert_unlocked_read(int fd)
{
    (void)fd;
    g_assert_cmpint(pthread_mutex_trylock(&cache_lock), ==, 0);
    pthread_mutex_unlock(&cache_lock);
}
static void replace_during_read(int fd)
{
    struct stat status;
    g_assert_cmpint(pthread_mutex_trylock(&cache_lock), ==, 0);
    g_assert_cmpint(fstat(fd, &status), ==, 0);
    g_assert_cmpuint(status.st_nlink, ==, 1);
    if (hook_mutate) {
        g_assert_cmpint(g_chmod(hook_path, 0600), ==, 0);
        int output = open(hook_path, O_WRONLY);
        g_assert_cmpint(output, >=, 0);
        g_assert_cmpint(pwrite(output, "X", 1, 0), ==, 1);
        close(output);
    } else {
        g_assert_cmpint(g_unlink(hook_path), ==, 0);
        g_assert_true(g_file_set_contents(hook_path, hook_contents, -1, NULL));
    }
    pthread_mutex_unlock(&cache_lock);
}

static void test_pinned_cache_copy(const char *directory)
{
    char *path = g_build_filename(directory, "pinned-native", NULL);
    char error[256];
    char *snapshot = NULL;
    g_assert_true(g_file_set_contents(path, "original", 8, NULL));
    g_assert_cmpint(g_chmod(path, 0444), ==, 0);
    hook_path = path;
    hook_read_path = path;
    hook_contents = "replacement";
    hook_mutate = false;
    read_hook = replace_during_read;
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(snapshot_cached_file(path, directory, 4096, &snapshot,
        error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    gchar *bytes = NULL;
    gsize size;
    g_assert_true(g_file_get_contents(snapshot, &bytes, &size, NULL));
    g_assert_cmpmem(bytes, size, "original", 8);
    g_free(bytes);
    g_unlink(snapshot);
    g_clear_pointer(&snapshot, g_free);
    g_assert_cmpint(g_chmod(path, 0444), ==, 0);
    hook_mutate = true;
    read_hook = replace_during_read;
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(snapshot_cached_file(path, directory, 4096, &snapshot,
        error, sizeof(error)), ==, -1);
    pthread_mutex_unlock(&cache_lock);
    g_assert_null(snapshot);
    g_assert_nonnull(strstr(error, "changed while copying"));
    g_unlink(path);
    g_free(path);
}

static bool crash_after_manifest;
extern int rename(const char *from, const char *to);
int coverage_rename(const char *from, const char *to)
{
    int result = rename(from, to);
    if (!result && crash_after_manifest && g_str_has_suffix(to, ".current")) {
        _exit(88);
    }
    return result;
}

static uint32_t coverage_abi(void) { return LAT_AOT_V2_ABI_VERSION; }
static const char *coverage_id(void) { return LATC_BUILD_ID; }
void *coverage_dlopen(const char *path, int flags)
{
    (void)path;
    (void)flags;
    return (void *)1;
}
void *coverage_dlsym(void *handle, const char *name)
{
    (void)handle;
    return !strcmp(name, "lat_aot_runtime_abi_version") ?
        (void *)coverage_abi : (void *)coverage_id;
}
int coverage_dlclose(void *handle) { (void)handle; return 0; }
#define main module_coverage_fixture_main
#include "test-module-coverage.c"
#undef main

static int effective_config_fd(const LatTranslationConfig *config, bool sealed)
{
    g_autoptr(GBytes) encoded = NULL;
    g_assert_cmpint(lat_translation_config_encode(config, &encoded, NULL, 0), ==, 0);
    gsize size;
    const void *bytes = g_bytes_get_data(encoded, &size);
    int fd = memfd_create("test-effective-config", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, bytes, size), ==, size);
    if (sealed) g_assert_cmpint(fcntl(fd, F_ADD_SEALS,
        F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL), ==, 0);
    return fd;
}

static void test_two_file_recovery(void)
{
    g_autofree char *cache = g_dir_make_tmp("latcd-two-file-XXXXXX", NULL);
    g_assert_nonnull(cache);
    g_autofree char *guest = g_build_filename(cache, "source", NULL);
    g_autofree char *temporary = g_build_filename(cache, ".tmp", NULL);
    unsigned char x86[LAT_AOT_TEST_FILE_SIZE] = {0};
    lat_aot_test_build_elf(x86);
    ((Elf64_Ehdr *)(void *)x86)->e_machine = EM_X86_64;
    g_assert_true(g_file_set_contents(guest, (const char *)x86, sizeof(x86), NULL));
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    int source_fd = open(guest, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(source_fd, >=, 0);
    uint8_t digest[32];
    g_assert_cmpint(hash_source(source_fd, sizeof(x86), digest, false, NULL, 0), ==, 0);
    char source[65];
    digest_hex(digest, source);
    LatSingleCurrent current = {.sequence = 71};
    g_assert_cmpint(hex_digest(LATC_BUILD_ID, current.build_id), ==, 0);
    LatTranslationConfig effective;
    g_assert_cmpint(lat_translation_config_init(&effective, LATC_BUILD_ID,
        LAT_CONFIG_ABI_X86_64, 1, NULL, 0), ==, 0);
    effective.compatibility_complete = true;
    effective.values[LAT_CONFIG_PARALLEL] = 1;
    g_assert_cmpint(lat_translation_config_digest(&effective, current.config_sha256,
                                                 NULL, 0), ==, 0);
    int match = effective_config_fd(&effective, true);
    int unsealed = effective_config_fd(&effective, false);
    effective.values[LAT_CONFIG_CVT_OPT] = 1;
    int mismatch = effective_config_fd(&effective, true);
    effective.compatibility_complete = false;
    int incomplete = effective_config_fd(&effective, true);
    snprintf(current.module, sizeof(current.module), "%s-%s.so", source, source);
    g_autofree char *module = g_build_filename(cache, current.module, NULL);
    g_autofree char *manifest = g_strdup_printf("%s/%s.current", cache, source);
    LatAotTbV2 tb = {.guest_rva = 0x400, .host_size = 4, .flags = 3};
    gsize size;
    LatAotTbV2 actual[] = {tb, {.guest_rva = 0x410, .host_offset = 4,
                                .host_size = 4, .flags = 3}};
    g_autofree char *data = single_module_data(module, &size, actual,
                                               G_N_ELEMENTS(actual), 1);
    LatAotNoteV2 *note = (void *)(data + LAT_AOT_TEST_NOTE_OFFSET + 16);
    memcpy(note->source_sha256, digest, 32);
    expected_codegen_id(note->codegen_id);
    LatTbKeyFileHeader *keys = (void *)(data + 0xd00);
    *keys = (LatTbKeyFileHeader){.magic = LAT_TB_KEY_SET_MAGIC,
        .version = LAT_TB_KEY_SET_VERSION, .header_size = sizeof(*keys),
        .record_count = 1, .sequence = current.sequence};
    memcpy(keys->source_sha256, digest, 32);
    *(LatTbKey *)(keys + 1) = (LatTbKey){.guest_rva = tb.guest_rva, .flags = tb.flags};
    memcpy(data + 0xe00, current.config_sha256, sizeof(current.config_sha256));
    g_autoptr(LatFileDigest) sum = lat_file_digest_new();
    lat_file_digest_update(sum, (const unsigned char *)data, size);
    gsize hash_size = 32;
    lat_file_digest_get(sum, current.module_sha256, &hash_size);
    g_assert_true(g_file_set_contents(module, data, size, NULL));
    g_assert_cmpint(g_chmod(module, 0444), ==, 0);
    LatcdConfig config = {.cache_dir = cache, .x86_rootfs = cache,
                          .max_input = sizeof(x86)};
    for (unsigned i = 0; i < 3; i++) {
        if (i == 2) current.module_sha256[0] ^= 1;
        g_autofree char *text = lat_single_current_encode(digest, &current);
        g_assert_nonnull(text);
        g_assert_true(g_file_set_contents(manifest, text, -1, NULL));
        g_assert_cmpint(g_chmod(manifest, 0444), ==, 0);
        LatcdService service = {.config = &config, .single_generation = i != 0,
            .lock = PTHREAD_MUTEX_INITIALIZER,
            .source_states = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free)};
        load_persisted_source_states(&service);
        load_single_generation_currents(&service);
        LatcdSourceState *state = g_hash_table_lookup(service.source_states, source);
        if (!i) {
            g_assert_null(state);
        } else {
            g_assert_nonnull(state);
            g_assert_true(state->single_generation_needs_configured_request);
            g_assert_cmpuint(state->single_generation_complete, ==, i == 1);
        }
        g_assert_cmpuint(service.next_sequence, ==, i == 1 ? current.sequence : 0);
        LatcdResponseV2 reply;
        response_init(&reply, 4);
        configured_current_request(&service, source_fd, -1, match, &reply);
        g_assert_cmpint(reply.status, ==, !i ? LATCD_STATUS_BAD_REQUEST :
                                       i == 1 ? LATCD_STATUS_OK : LATCD_STATUS_INVALID_MODULE);
        g_assert_cmpuint(reply.published_sequence, ==, i == 1 ? 71 : 0);
        if (i == 1) {
            g_assert_cmpuint(state->accepted_sequence, ==, 71);
            g_assert_cmpuint(state->runtime_accepted_sequence, ==, 71);
            g_assert_cmpuint(state->published_sequence, ==, 71);
            g_autofree char *saved_mode = g_strdup(g_getenv("LATCD_SINGLE_GENERATION"));
            g_setenv("LATCD_SINGLE_GENERATION", "1", TRUE);
            LatcdConfig pressure = config;
            pressure.max_cache_bytes = size + strlen(text);
            g_assert_cmpint(cache_make_room(&pressure, 0, "", true, NULL, 0), ==, 0);
            pressure.max_cache_bytes--;
            g_assert_cmpint(cache_make_room(&pressure, 0, "", true, NULL, 0), ==, -1);
            g_assert_true(g_file_test(module, G_FILE_TEST_IS_REGULAR));
            g_assert_true(g_file_test(manifest, G_FILE_TEST_IS_REGULAR));
            if (saved_mode) g_setenv("LATCD_SINGLE_GENERATION", saved_mode, TRUE);
            else g_unsetenv("LATCD_SINGLE_GENERATION");
            const int configs[] = {mismatch, unsealed, incomplete};
            for (size_t j = 0; j < G_N_ELEMENTS(configs); j++) {
                response_init(&reply, 5);
                configured_current_request(&service, source_fd, -1, configs[j], &reply);
                g_assert_cmpint(reply.status, ==, j ? LATCD_STATUS_BAD_REQUEST :
                                                     LATCD_STATUS_INVALID_MODULE);
                g_assert_cmpuint(reply.published_sequence, ==, 0);
            }
            LatTbKey requested = {.guest_rva = tb.guest_rva, .flags = tb.flags};
            LatTbKeySet set = {.count = 1, .keys = &requested};
            memcpy(set.source_sha256, digest, 32);
            for (unsigned j = 0; j < 2; j++) {
                int fd = memfd_create("test-request", MFD_CLOEXEC);
                g_assert_cmpint(fd, >=, 0);
                if (j) requested.guest_rva = actual[1].guest_rva;
                g_assert_cmpint(lat_tb_key_set_write_fd(fd, &set, NULL, 0), ==, 0);
                response_init(&reply, 6);
                configured_current_request(&service, source_fd, fd, match, &reply);
                g_assert_cmpint(reply.status, ==, LATCD_STATUS_OK);
                g_assert_cmpuint(reply.published_sequence, ==, j ? 0 : 71);
                close(fd);
            }
            g_assert_cmpuint(service.cache_hits, ==, 2);
        }
        if (i) {
            LatcdRequestV2 request = {.operation = LATCD_OP_SUBMIT_KEYS, .request_id = 1};
            LatcdResponseV2 response;
            g_assert_cmpint(service_queue_request(&service, source_fd, -1,
                                                  NULL, &request, &response), ==, -1);
            g_assert_cmpuint(response.status, ==, LATCD_STATUS_INVALID_MODULE);
            g_assert_cmpuint(response.published_sequence, ==, 0);
            if (single_generation_enabled()) {
                response_init(&response, 3);
                g_assert_cmpint(process_request(&config, source_fd, -1, false,
                                                &response), ==, -1);
                g_assert_cmpuint(response.status, ==, LATCD_STATUS_INVALID_MODULE);
                g_assert_cmpuint(response.published_sequence, ==, 0);
            }
            int sockets[2];
            g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
            int worker_fd = dup(source_fd);
            g_assert_cmpint(worker_fd, >=, 0);
            LatcdPrecompileRequest *work = g_new(LatcdPrecompileRequest, 1);
            *work = (LatcdPrecompileRequest){.config = &config, .service = &service,
                .source_fd = worker_fd, .config_fd = -1,
                .client_fd = sockets[0], .request_id = 2};
            atomic_fetch_add(&active_precompiles, 1);
            precompile_request_worker(work, NULL);
            g_assert_cmpint(latcd_receive_response(sockets[1], &response, NULL, 0), ==, 0);
            g_assert_cmpuint(response.status, ==, LATCD_STATUS_INVALID_MODULE);
            g_assert_cmpuint(response.published_sequence, ==, 0);
            close(sockets[1]);
        }
        pthread_mutex_destroy(&service.lock);
        g_hash_table_destroy(service.source_states);
        g_assert_cmpint(g_unlink(manifest), ==, 0);
    }
    close(source_fd);
    close(match);
    close(unsealed);
    close(mismatch);
    close(incomplete);
    g_assert_cmpint(g_unlink(guest), ==, 0);
    g_assert_cmpint(g_rmdir(temporary), ==, 0);
    if (trusted_identities_enabled()) {
        struct stat st;
        g_assert_cmpint(g_stat(module, &st), ==, 0);
        g_autofree char *name = file_identity_name(&st);
        g_autofree char *identities = g_build_filename(cache, ".native-identities", NULL);
        g_autofree char *record = g_build_filename(identities, name, NULL);
        g_assert_cmpint(g_unlink(record), ==, 0);
        g_assert_cmpint(g_rmdir(identities), ==, 0);
    }
    g_assert_cmpint(g_unlink(module), ==, 0);
    g_assert_cmpint(g_rmdir(cache), ==, 0);
}

static void daemon_fixture(const char *path, const LatAotTbV2 *keys, size_t count)
{
    write_module(path, keys, count, 0);
    gchar *data = NULL;
    gsize size = 0;
    g_assert_true(g_file_get_contents(path, &data, &size, NULL));
    LatAotNoteV2 *note = (void *)(data + LAT_AOT_TEST_NOTE_OFFSET + 16);
    expected_codegen_id(note->codegen_id);
    g_assert_true(g_file_set_contents(path, data, size, NULL));
    g_assert_cmpint(g_chmod(path, 0444), ==, 0);
    g_free(data);
}

static void remove_fixture_tree(const char *path)
{
    GDir *directory = g_dir_open(path, 0, NULL);
    g_assert_nonnull(directory);
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        char *child = g_build_filename(path, name, NULL);
        if (g_file_test(child, G_FILE_TEST_IS_DIR)) remove_fixture_tree(child);
        else g_assert_cmpint(g_unlink(child), ==, 0);
        g_free(child);
    }
    g_dir_close(directory);
    g_assert_cmpint(g_rmdir(path), ==, 0);
}

static int open_test_tbset(const char *path, const LatTbKeySet *keys)
{
    char error[256] = {0};
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(lat_tb_key_set_write_fd(fd, keys, error, sizeof(error)), ==, 0);
    g_assert_cmpint(close(fd), ==, 0);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(fd, >=, 0);
    return fd;
}

static void test_pe_snapshots(void)
{
    char *directory = g_dir_make_tmp("latcd-pe-snapshot-XXXXXX", NULL);
    g_assert_nonnull(directory);
    char *source = g_build_filename(directory, "source.exe", NULL);
    char *input = g_build_filename(directory, "input.tbset", NULL);
    uint8_t file[FIXTURE_SIZE], expected[32], digest[32], hashed[32];
    build_pe_fixture(file);
    g_assert_true(g_file_set_contents(source, (const char *)file, sizeof(file), NULL));
    LatFileDigest *checksum = lat_file_digest_new();
    lat_file_digest_update(checksum, file, sizeof(file));
    gsize digest_size = sizeof(expected);
    lat_file_digest_get(checksum, expected, &digest_size);
    lat_file_digest_free(checksum);
    int source_fd = open(source, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(source_fd, >=, 0);
    char error[256] = {0};
    char *snapshot = NULL;
    struct stat identity, original;
    g_assert_cmpint(fstat(source_fd, &original), ==, 0);
    g_assert_cmpint(snapshot_source(source_fd, directory, sizeof(file),
        &snapshot, digest, &identity, NULL, error, sizeof(error)), ==, 0);
    g_assert_cmpmem(digest, sizeof(digest), expected, sizeof(expected));
    g_assert_true(metadata_equal(&identity, &original));
    gchar *contents = NULL;
    gsize size = 0;
    g_assert_true(g_file_get_contents(snapshot, &contents, &size, NULL));
    g_assert_cmpmem(contents, size, file, sizeof(file));
    g_free(contents);
    g_assert_cmpint(hash_source(source_fd, sizeof(file), hashed, false,
                                error, sizeof(error)), ==, 0);
    g_assert_cmpmem(hashed, sizeof(hashed), expected, sizeof(expected));

    LatTbKey valid[] = {{.guest_rva = 0x2020, .flags = 3},
                        {.guest_rva = 0x41ff, .flags = 3}};
    LatTbKeySet keys = {.keys = valid, .count = G_N_ELEMENTS(valid), .sequence = 7};
    memcpy(keys.source_sha256, digest, sizeof(digest));
    int input_fd = open_test_tbset(input, &keys);
    char *key_snapshot = NULL;
    g_assert_cmpint(snapshot_tbset(input_fd, snapshot, directory, digest, false,
                          NULL, NULL, &key_snapshot, error, sizeof(error)), ==, 0);
    LatTbKeySet captured;
    g_assert_cmpint(lat_tb_key_set_read_file(key_snapshot, digest, &captured,
                                            error, sizeof(error)), ==, 0);
    g_assert_cmpuint(captured.count, ==, keys.count);
    g_assert_cmpuint(captured.sequence, ==, keys.sequence);
    g_assert_cmpmem(captured.keys, captured.count * sizeof(*captured.keys),
                    valid, sizeof(valid));
    lat_tb_key_set_destroy(&captured);
    g_assert_cmpint(g_unlink(key_snapshot), ==, 0);
    g_clear_pointer(&key_snapshot, g_free);

    LatcdConfig service_config = { .cache_dir = directory };
    LatTranslationConfig translation;
    g_assert_cmpint(lat_translation_config_init(&translation, LATC_BUILD_ID,
        LAT_CONFIG_ABI_X86_64, 1, error, sizeof(error)), ==, 0);
    translation.values[LAT_CONFIG_PARALLEL] = 1;
    g_autofree char *config_path = pe_config_path(&service_config, digest);
    g_assert_cmpint(snapshot_tbset(input_fd, snapshot, directory, digest, false,
        &service_config, NULL, &key_snapshot, error, sizeof(error)), ==, -1);
    g_assert_false(g_file_test(config_path, G_FILE_TEST_EXISTS));
    for (int attempt = 0; attempt < 3; attempt++) {
        g_autoptr(GBytes) encoded = NULL;
        g_assert_cmpint(lat_translation_config_encode(&translation, &encoded,
            error, sizeof(error)), ==, 0);
        gsize config_size;
        const void *bytes = g_bytes_get_data(encoded, &config_size);
        int submitted = memfd_create("pe-submission", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        g_assert_cmpint(submitted, >=, 0);
        g_assert_cmpint(lat_tb_key_set_write_fd(submitted, &keys, error,
            sizeof(error)), ==, 0);
        g_assert_cmpint(lat_tb_key_set_append_submission_config(submitted,
            bytes, config_size, error, sizeof(error)), ==, 0);
        g_assert_cmpint(lat_tb_key_set_read_fd(submitted, digest, &captured,
            error, sizeof(error)), ==, -1);
        if (attempt) {
            g_assert_cmpint(fcntl(submitted, F_ADD_SEALS,
                F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK), ==, 0);
        }
        g_assert_cmpint(snapshot_tbset(submitted, snapshot, directory, digest, false,
            &service_config, NULL, &key_snapshot, error, sizeof(error)), ==,
            attempt == 1 ? 0 : -1);
        if (attempt == 1) {
            uint8_t admitted[LAT_AOT_V2_PE_CONFIG_CAPACITY];
            g_assert_cmpint(read_pe_config(config_path, admitted,
                sizeof(admitted)), ==, (ssize_t)config_size);
            g_assert_cmpmem(admitted, config_size, bytes, config_size);
            g_assert_cmpint(lat_tb_key_set_read_file(key_snapshot, digest,
                &captured, error, sizeof(error)), ==, 0);
            lat_tb_key_set_destroy(&captured);
            g_assert_cmpint(g_unlink(key_snapshot), ==, 0);
            g_clear_pointer(&key_snapshot, g_free);
            translation.values[LAT_CONFIG_SOFTFPU] = 1;
        } else {
            g_assert_null(key_snapshot);
        }
        if (attempt == 2) g_assert_nonnull(strstr(error, "configuration differs"));
        g_assert_cmpint(close(submitted), ==, 0);
    }

    digest[0] ^= 1;
    g_assert_cmpint(snapshot_tbset(input_fd, snapshot, directory, digest, false,
                          NULL, NULL, &key_snapshot, error, sizeof(error)), ==, -1);
    g_assert_null(key_snapshot);
    digest[0] ^= 1;
    g_assert_cmpint(close(input_fd), ==, 0);

    /* Section names do not grant execute; raw padding and virtual zero fill
     * cannot be translated from source-file bytes. */
    static const uint64_t denied[] = {0x100, 0x2180, 0x3000, 0x4200, 0x427f};
    for (size_t i = 0; i < G_N_ELEMENTS(denied); i++) {
        valid[0].guest_rva = denied[i];
        keys.count = 1;
        input_fd = open_test_tbset(input, &keys);
        g_assert_cmpint(snapshot_tbset(input_fd, snapshot, directory, digest, false,
            NULL, NULL, &key_snapshot, error, sizeof(error)), ==, -1);
        g_assert_null(key_snapshot);
        g_assert_nonnull(strstr(error, "outside executable segments"));
        g_assert_cmpint(close(input_fd), ==, 0);
    }

    g_assert_cmpint(close(source_fd), ==, 0);
    g_assert_cmpint(g_unlink(snapshot), ==, 0);
    g_clear_pointer(&snapshot, g_free);
    g_assert_true(g_file_set_contents(source, (const char *)file, 0x9ff, NULL));
    source_fd = open(source, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(source_fd, >=, 0);
    g_assert_cmpint(snapshot_source(source_fd, directory, sizeof(file),
        &snapshot, digest, NULL, NULL, error, sizeof(error)), ==, -1);
    g_assert_null(snapshot);
    g_assert_cmpint(close(source_fd), ==, 0);
    remove_fixture_tree(directory);
    g_free(input);
    g_free(source);
    g_free(directory);
    puts("test-latcd-pe-snapshots: PASS source/hash exact-key wrong-SHA nonexec padding zero-fill truncated");
}

static const LatcdConfig *cleanup_config;
static const char *cleanup_names[6];
static char cleanup_hex[65];
static const LatAotModuleInfoV2 *cleanup_info;
static void publish_during_digest(int fd)
{
    (void)fd;
    char error[256];
    g_assert_cmpint(pthread_mutex_trylock(&cache_lock), ==, 0);
    g_assert_cmpint(publish_current_index(cleanup_config, cleanup_hex,
        cleanup_names[0], cleanup_names[1], cleanup_names[2], cleanup_info,
        5, true, error, sizeof(error)), ==, 0);
    g_assert_nonnull(publication_pins); /* Outer pin outlives nested commit. */
    pthread_mutex_unlock(&cache_lock);
}

static void cleanup_during_digest(int fd)
{
    (void)fd;
    char error[256];
    g_assert_cmpint(pthread_mutex_trylock(&cache_lock), ==, 0);
    g_assert_cmpint(cache_make_room(cleanup_config, 0, "", true,
        error, sizeof(error)), ==, 0);
    for (unsigned i = 0; i < G_N_ELEMENTS(cleanup_names); i++) {
        if (!cleanup_names[i]) continue;
        char *path = g_build_filename(cleanup_config->cache_dir,
                                      cleanup_names[i], NULL);
        g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
        g_free(path);
    }
    /* Capacity pressure must not evict the old rollback during publication. */
    LatcdConfig pressure = *cleanup_config;
    pressure.max_cache_bytes = 0;
    for (unsigned i = 0; i < G_N_ELEMENTS(cleanup_names); i++) {
        if (!cleanup_names[i]) continue;
        char *path = g_build_filename(pressure.cache_dir, cleanup_names[i], NULL);
        pressure.max_cache_bytes = cache_add_regular_file_size(
            pressure.max_cache_bytes, path);
        g_free(path);
    }
    pressure.max_cache_bytes--;
    g_assert_cmpint(cache_make_room(&pressure, 0, "", true,
        error, sizeof(error)), ==, -1);
    g_assert_nonnull(strstr(error, "non-evictable"));
    LatcdCurrentManifest selected = {0};
    g_assert_cmpint(current_manifest_read(cleanup_config, cleanup_hex,
        &selected), ==, 0);
    g_assert_cmpstr(selected.module, ==, cleanup_names[0]);
    current_manifest_clear(&selected);
    pthread_mutex_unlock(&cache_lock);
}

static void test_compressed_native_storage(void)
{
    char *directory = g_dir_make_tmp("latcd-zstd-native-XXXXXX", NULL);
    g_assert_nonnull(directory);
    char *temporary = g_build_filename(directory, ".tmp", NULL);
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    char error[256] = {0};
    uint8_t digest[32];
    memset(digest, 0x11, sizeof(digest));
    char hex[65];
    digest_hex(digest, hex);
    char *module_name = g_strdup_printf("%s-compressed.so", hex);
    char *module_path = g_build_filename(directory, module_name, NULL);
    LatAotTbV2 keys[] = {{.guest_rva = 0x100, .flags = 3},
                         {.guest_rva = 0x200, .flags = 3}};
    daemon_fixture(module_path, keys, G_N_ELEMENTS(keys));
    LatAotModuleInfoV2 info;
    g_assert_cmpint(lat_aot_v2_module_inspect_file(module_path, &info,
        error, sizeof(error)), ==, 0);

    size_t size = 256 * 1024 + 17;
    uint8_t *bytes = g_malloc(size);
    for (size_t i = 0; i < size; i++) bytes[i] = (uint8_t)(i * 13);
    char *raw_name = g_strdup_printf("%s-compressed.native", hex);
    char *raw_path = g_build_filename(directory, raw_name, NULL);
    g_assert_true(g_file_set_contents(raw_path, (const char *)bytes, size, NULL));
    g_assert_cmpint(g_chmod(raw_path, 0444), ==, 0);
    int raw_fd = open(raw_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(raw_fd, >=, 0);
    LatcdNativeIdentity identity;
    char *compressed_temp = NULL;
    g_assert_cmpint(compress_native_fd(raw_fd, UINT64_MAX, temporary,
        &compressed_temp, &identity, error, sizeof(error)), ==, 0);
    close(raw_fd);
    g_assert_nonnull(compressed_temp);
    g_assert_cmpuint(identity.raw_size, ==, size);
    g_assert_cmpuint(identity.file_size, >, sizeof(LatcdNativeZstdHeader));
    g_assert_cmpuint(identity.file_size, <, size);

    char *compressed_name = g_strdup_printf("%s-compressed.native.zst", hex);
    char *compressed_path = g_build_filename(directory, compressed_name, NULL);
    g_assert_cmpint(link(compressed_temp, compressed_path), ==, 0);
    g_assert_cmpint(g_unlink(compressed_temp), ==, 0);
    g_free(compressed_temp);
    LatcdConfig config = {.cache_dir = directory, .compress_native = true,
        .file_size_limit = UINT64_MAX};
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, hex, module_name,
        compressed_name, "", &info, 1, true, error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    LatcdCurrentManifest manifest = {0};
    g_assert_cmpint(current_manifest_read(&config, hex, &manifest), ==, 0);
    g_assert_cmpuint(manifest.version, ==, 7);
    g_assert_cmpint(manifest.native_storage, ==, LATCD_NATIVE_STORAGE_ZSTD);
    g_assert_cmpstr(manifest.native, ==, compressed_name);
    g_assert_cmpuint(manifest.native_size, ==, size);
    g_assert_cmpuint(manifest.native_file_size, ==, identity.file_size);
    g_assert_cmpstr(manifest.native_sha256, ==, identity.raw_sha256);
    g_assert_cmpstr(manifest.native_file_sha256, ==, identity.file_sha256);
    g_assert_cmpint(native_manifest_valid(&config, &manifest, error,
        sizeof(error)), ==, 0);
    char *snapshot_native = NULL, *snapshot_module = NULL;
    pthread_mutex_lock(&cache_lock);
    int snapshot_result = snapshot_current_pair(&config, &manifest, digest,
        temporary, &snapshot_native, &snapshot_module, error,
        sizeof(error));
    pthread_mutex_unlock(&cache_lock);
    if (snapshot_result)
        g_printerr("compressed snapshot failed: %s\n", error);
    g_assert_cmpint(snapshot_result, ==, 0);
    g_assert_nonnull(snapshot_native);
    g_assert_nonnull(snapshot_module);
    gchar *roundtrip = NULL;
    gsize roundtrip_size = 0;
    g_assert_true(g_file_get_contents(snapshot_native, &roundtrip,
                                     &roundtrip_size, NULL));
    g_assert_cmpuint(roundtrip_size, ==, size);
    g_assert_cmpmem(roundtrip, roundtrip_size, bytes, size);
    g_free(roundtrip);
    g_assert_cmpint(g_unlink(snapshot_native), ==, 0);
    g_assert_cmpint(g_unlink(snapshot_module), ==, 0);
    g_free(snapshot_native);
    g_free(snapshot_module);

    gchar *compressed_data = NULL;
    gsize compressed_size = 0;
    g_assert_true(g_file_get_contents(compressed_path, &compressed_data,
                                     &compressed_size, NULL));
    char *truncated_path = g_build_filename(directory, "truncated.native.zst",
                                             NULL);
    g_assert_true(g_file_set_contents(truncated_path, compressed_data,
                                     compressed_size - 16, NULL));
    g_assert_cmpint(g_chmod(truncated_path, 0444), ==, 0);
    int truncated_fd = open(truncated_path,
                            O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(truncated_fd, >=, 0);
    char truncated_error[256] = {0};
    snapshot_native = NULL;
    g_assert_cmpint(snapshot_zstd_native_fd(truncated_fd, size,
        manifest.native_sha256, UINT64_MAX, temporary, &snapshot_native,
        truncated_error, sizeof(truncated_error)), ==, -1);
    g_assert_null(snapshot_native);
    close(truncated_fd);
    g_assert_cmpint(g_unlink(truncated_path), ==, 0);
    g_free(truncated_path);
    g_free(compressed_data);
    current_manifest_clear(&manifest);

    g_assert_cmpint(g_chmod(compressed_path, 0600), ==, 0);
    int corrupt_fd = open(compressed_path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(corrupt_fd, >=, 0);
    g_assert_cmpint(pwrite(corrupt_fd, "X", 1,
        sizeof(LatcdNativeZstdHeader) + 8), ==, 1);
    close(corrupt_fd);
    g_assert_cmpint(g_chmod(compressed_path, 0444), ==, 0);
    g_assert_cmpint(current_manifest_read(&config, hex, &manifest), ==, 0);
    g_assert_cmpint(native_manifest_valid(&config, &manifest, error,
        sizeof(error)), ==, -1);
    current_manifest_clear(&manifest);

    char *raw_current_name = g_strdup_printf("%s-raw-current.native", hex);
    char *raw_current_path = g_build_filename(directory, raw_current_name, NULL);
    g_assert_true(g_file_set_contents(raw_current_path, (const char *)bytes,
                                     size, NULL));
    g_assert_cmpint(g_chmod(raw_current_path, 0444), ==, 0);
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, hex, module_name,
        raw_current_name, "", &info, 2, true, error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    g_assert_cmpint(current_manifest_read(&config, hex, &manifest), ==, 0);
    g_assert_cmpuint(manifest.version, ==, 6);
    g_assert_cmpint(manifest.native_storage, ==, LATCD_NATIVE_STORAGE_RAW);
    current_manifest_clear(&manifest);
    pthread_mutex_lock(&cache_lock);
    int migration = migrate_current_native(&config, hex, digest,
                                           temporary, error, sizeof(error));
    pthread_mutex_unlock(&cache_lock);
    g_assert_cmpint(migration, ==, 1);
    g_assert_cmpint(current_manifest_read(&config, hex, &manifest), ==, 0);
    g_assert_cmpstr(manifest.module, ==, module_name);
    g_assert_cmpuint(manifest.version, ==, 7);
    g_assert_cmpint(manifest.native_storage, ==, LATCD_NATIVE_STORAGE_ZSTD);
    g_assert_true(g_str_has_suffix(manifest.native,
                                  LATCD_NATIVE_ZSTD_SUFFIX));
    g_assert_cmpint(native_manifest_valid(&config, &manifest, error,
        sizeof(error)), ==, 0);
    current_manifest_clear(&manifest);

    g_free(raw_current_path);
    g_free(raw_current_name);
    g_free(compressed_path);
    g_free(compressed_name);
    g_free(raw_path);
    g_free(raw_name);
    g_free(module_path);
    g_free(module_name);
    g_free(bytes);
    remove_fixture_tree(directory);
    g_free(temporary);
    g_free(directory);
}

static void test_publish_snapshot_compression(const char *compiler)
{
    char *directory = g_dir_make_tmp("latcd-zstd-publish-XXXXXX", NULL);
    g_assert_nonnull(directory);
    char *temporary = g_build_filename(directory, ".tmp", NULL);
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    uint8_t digest[32];
    memset(digest, 0x11, sizeof(digest));
    char hex[65];
    digest_hex(digest, hex);
    char *module_name = g_strdup_printf("%s-publish.so", hex);
    char *module = g_build_filename(directory, module_name, NULL);
    LatAotTbV2 keys[] = {{.guest_rva = 0x100, .flags = 3},
                         {.guest_rva = 0x200, .flags = 3}};
    daemon_fixture(module, keys, G_N_ELEMENTS(keys));
    LatcdConfig config = {
        .cache_dir = directory,
        .compiler = compiler,
        .runner = compiler,
        .runtime_dir = directory,
        .max_input = UINT64_C(1 << 20),
        .address_space_limit = RLIM_INFINITY,
        .file_size_limit = UINT64_MAX,
        .max_queue_bytes = UINT64_C(1 << 20),
        .max_cache_bytes = UINT64_C(1 << 28),
        .max_jobs = 1,
        .workers = 1,
        .max_negative = 8,
        .negative_ms = 1,
        .cpu_seconds = 20,
        .open_files = 128,
        .compress_native = true,
    };
    setenv("LATCD_COMPILE_TMPDIR", temporary, 1);
    LatcdResponseV2 response = {0};
    g_assert_cmpint(publish_snapshot(&config, 0, module, NULL, NULL,
        false, digest, 1, &response, NULL), ==, 0);
    LatcdCurrentManifest manifest = {0};
    g_assert_cmpint(current_manifest_read(&config, hex, &manifest), ==, 0);
    g_assert_cmpuint(manifest.version, ==, 7);
    g_assert_cmpint(manifest.native_storage, ==, LATCD_NATIVE_STORAGE_ZSTD);
    g_assert_true(g_str_has_suffix(manifest.native, LATCD_NATIVE_ZSTD_SUFFIX));
    char *compressed = g_build_filename(directory, manifest.native, NULL);
    g_assert_true(g_file_test(compressed, G_FILE_TEST_IS_REGULAR));
    char *snapshot_native = NULL, *snapshot_module = NULL;
    char error[256] = {0};
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(snapshot_current_pair(&config, &manifest, digest,
        temporary, &snapshot_native, &snapshot_module, error,
        sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    gchar *native_data = NULL;
    gsize native_size = 0;
    g_assert_true(g_file_get_contents(snapshot_native, &native_data,
                                     &native_size, NULL));
    g_assert_cmpmem(native_data, native_size, "native", 6);
    g_free(native_data);
    g_assert_cmpint(g_unlink(snapshot_native), ==, 0);
    g_assert_cmpint(g_unlink(snapshot_module), ==, 0);
    g_free(snapshot_native);
    g_free(snapshot_module);
    current_manifest_clear(&manifest);
    g_free(compressed);
    g_free(module);
    g_free(module_name);
    remove_fixture_tree(directory);
    g_free(temporary);
    g_free(directory);
    unsetenv("LATCD_COMPILE_TMPDIR");
}

static void test_publication_cleanup(void)
{
    char *directory = g_dir_make_tmp("latcd-publish-pins-XXXXXX", NULL);
    char *temporary = g_build_filename(directory, ".tmp", NULL);
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    uint8_t digest[32];
    memset(digest, 0x11, sizeof(digest));
    digest_hex(digest, cleanup_hex);
    LatcdConfig config = {.cache_dir = directory,
        .max_cache_bytes = UINT64_C(1073741824)};
    char *names[6];
    const char *suffixes[] = {"so", "native", "tbset", "so", "native", "tbset"};
    for (unsigned i = 0; i < G_N_ELEMENTS(names); i++) {
        char generation[65];
        memset(generation, i < 3 ? 'a' : 'b', 64);
        generation[64] = '\0';
        names[i] = g_strdup_printf("%s-%s.%s", cleanup_hex, generation, suffixes[i]);
        if (i == 3 || i == 4) continue;
        cleanup_names[i] = names[i];
        char *path = g_build_filename(directory, names[i], NULL);
        LatAotTbV2 keys[] = {{.guest_rva = 0x100, .flags = 3},
                             {.guest_rva = 0x200, .flags = 3}};
        if (i % 3 == 0) daemon_fixture(path, keys, G_N_ELEMENTS(keys));
        else {
            g_assert_true(g_file_set_contents(path, "fixture", 7, NULL));
            g_assert_cmpint(g_chmod(path, 0444), ==, 0);
        }
        g_free(path);
    }
    char *module = g_build_filename(directory, names[0], NULL);
    LatAotModuleInfoV2 info;
    char error[256];
    g_assert_cmpint(lat_aot_v2_module_inspect_file(module, &info,
        error, sizeof(error)), ==, 0);
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, cleanup_hex, names[0],
        names[1], names[2], &info, 1, true, error, sizeof(error)), ==, 0);
    cleanup_config = &config;
    hook_read_path = module;
    read_hook = cleanup_during_digest;
    /* Covered-TB publication keeps the pair but stages an unreferenced set. */
    g_assert_cmpint(publish_current_index(&config, cleanup_hex, names[0],
        names[1], names[5], &info, 2, false, error, sizeof(error)), ==, 0);
    g_assert_null(read_hook);
    /* A newly compiled pair is also unreferenced until manifest commit. */
    char *new_module = g_build_filename(directory, names[3], NULL);
    daemon_fixture(new_module, (LatAotTbV2[]) {
        {.guest_rva = 0x100, .flags = 3}, {.guest_rva = 0x200, .flags = 3}}, 2);
    char *new_native = g_build_filename(directory, names[4], NULL);
    g_assert_true(g_file_set_contents(new_native, "fixture", 7, NULL));
    g_assert_cmpint(g_chmod(new_native, 0444), ==, 0);
    cleanup_names[2] = names[5];
    cleanup_names[3] = names[3];
    cleanup_names[4] = names[4];
    cleanup_names[5] = NULL;
    hook_read_path = new_module;
    read_hook = cleanup_during_digest;
    g_assert_cmpint(publish_current_index(&config, cleanup_hex, names[3],
        names[4], names[5], &info, 3, true, error, sizeof(error)), ==, 0);
    g_assert_null(read_hook);
    g_assert_null(publication_pins);
    /* A path pin constrains internal cleanup, not external replacement. */
    char *new_tbset = g_build_filename(directory, names[5], NULL);
    hook_path = new_tbset;
    hook_contents = "replaced";
    hook_mutate = false;
    read_hook = replace_during_read;
    g_assert_cmpint(publish_current_index(&config, cleanup_hex, names[3],
        names[4], names[5], &info, 4, true, error, sizeof(error)), ==, -1);
    g_assert_nonnull(strstr(error, "changed during digest"));
    g_assert_null(publication_pins);
    g_assert_cmpint(g_chmod(new_tbset, 0444), ==, 0);
    cleanup_info = &info;
    read_hook = publish_during_digest;
    g_assert_cmpint(publish_current_index(&config, cleanup_hex, names[3],
        names[4], names[5], &info, 4, true, error, sizeof(error)), ==, -1);
    g_assert_nonnull(strstr(error, "changed during digest"));
    g_assert_null(publication_pins);
    LatcdCurrentManifest latest = {0};
    g_assert_cmpint(current_manifest_read(&config, cleanup_hex, &latest), ==, 0);
    g_assert_cmpuint(latest.published_sequence, ==, 5);
    g_assert_cmpstr(latest.module, ==, names[0]);
    g_assert_cmpstr(latest.tbset, ==, names[5]);
    current_manifest_clear(&latest);
    g_assert_cmpint(g_unlink(new_tbset), ==, 0);
    g_assert_cmpint(publish_current_index(&config, cleanup_hex, names[3],
        names[4], names[5], &info, 6, true, error, sizeof(error)), ==, -1);
    g_assert_null(publication_pins);
    pthread_mutex_unlock(&cache_lock);
    cleanup_config = NULL;
    hook_read_path = NULL;
    for (unsigned i = 0; i < G_N_ELEMENTS(names); i++) {
        cleanup_names[i] = NULL;
        g_free(names[i]);
    }
    g_free(new_module);
    g_free(new_native);
    g_free(new_tbset);
    g_free(module);
    remove_fixture_tree(directory);
    g_free(temporary);
    g_free(directory);
}

static void test_incremental_retention(const char *compiler, unsigned mode)
{
    char *directory = g_dir_make_tmp("latcd-large-coverage-XXXXXX", NULL);
    char hex[65];
    uint8_t digest[32];
    memset(digest, 0x11, 32);
    digest_hex(digest, hex);
    char *temporary = g_build_filename(directory, ".tmp", NULL);
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    test_pinned_cache_copy(temporary);
    char *old_name = g_strdup_printf("%s-old.so", hex);
    char *native_name = g_strdup_printf("%s-old.native", hex);
    char *input_name = g_strdup_printf("%s-input.tbset", hex);
    char *old = g_build_filename(directory, old_name, NULL);
    char *source = g_build_filename(directory, "source.so", NULL);
    char *native = g_build_filename(directory, native_name, NULL);
    char *input = g_build_filename(directory, input_name, NULL);
    char *delta = g_build_filename(directory, "delta.tbset", NULL);
    char *marker = g_strconcat(source, ".mode", NULL);
    char *calls = g_strconcat(source, ".calls", NULL);
    char *partial = g_strconcat(source, ".partial", NULL);
    const size_t count = mode < 4 ? LAT_AOT_V2_TBSET_RECORD_LIMIT + 1 : 2;
    uint8_t codegen[32];
    expected_codegen_id(codegen);
    const char *modules[] = {old, source, partial};
    for (unsigned i = 0; i < G_N_ELEMENTS(modules); i++) {
        write_large_module(modules[i], count + (i == 1 && mode != 2));
        g_assert_cmpint(g_chmod(modules[i], 0600), ==, 0);
        int fd = g_open(modules[i], O_RDWR, 0);
        g_assert_cmpint(fd, >=, 0);
        g_assert_cmpint(pwrite(fd, codegen, 32, LAT_AOT_TEST_NOTE_OFFSET + 16 +
            offsetof(LatAotNoteV2, codegen_id)), ==, 32);
        close(fd);
        g_assert_cmpint(g_chmod(modules[i], 0444), ==, 0);
    }
    char mode_text[16];
    snprintf(mode_text, sizeof(mode_text), "%u", mode);
    g_assert_true(g_file_set_contents(marker, mode_text, -1, NULL));
    g_assert_true(g_file_set_contents(native, "native", 6, NULL));
    g_assert_cmpint(g_chmod(native, 0444), ==, 0);
    LatTbKey key = {.guest_rva = count + 1, .flags = 3};
    LatTbKeySet keys = {.keys = &key, .count = 1, .sequence = 7};
    memcpy(keys.source_sha256, digest, 32);
    for (unsigned i = 0; i < 2; i++) {
        int fd = g_open(i ? delta : input, O_RDWR | O_CREAT | O_EXCL, 0600);
        g_assert_cmpint(fd, >=, 0);
        char error[256];
        g_assert_cmpint(lat_tb_key_set_write_fd(fd, &keys, error, sizeof(error)), ==, 0);
        g_assert_cmpint(fchmod(fd, 0444), ==, 0);
        close(fd);
    }
    LatcdConfig config = {.cache_dir = directory, .compiler = compiler,
        .runner = compiler, .runtime_dir = directory, .workers = 1,
        .cpu_seconds = 20, .open_files = 128,
        .max_cache_bytes = UINT64_C(1073741824),
        .address_space_limit = RLIM_INFINITY, .file_size_limit = RLIM_INFINITY};
    char error[256];
    LatAotModuleInfoV2 info;
    g_assert_cmpint(lat_aot_v2_module_inspect_file(old, &info, error, sizeof(error)), ==, 0);
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, hex, old_name, native_name,
        input_name, &info, 1, true, error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    if (mode == 3) g_assert_cmpint(g_unlink(native), ==, 0);
    g_assert_cmpint(persisted_manifest_valid(&config, hex, digest), ==, mode != 3);
    char *manifest = g_strdup_printf("%s/%s.current", directory, hex);
    gchar *before, *after;
    g_assert_true(g_file_get_contents(manifest, &before, NULL, NULL));
    LatcdResponseV2 response = {0};
    int result = publish_snapshot(&config, 0, source, delta, input, false,
                                  digest, 7, &response, NULL);
    g_assert_true(g_file_get_contents(manifest, &after, NULL, NULL));
    if (!mode || mode == 4 || mode == 5) {
        if (result) g_printerr("large incremental: %s\n", response.message);
        g_assert_cmpint(result, ==, 0);
        g_assert_cmpstr(before, !=, after);
        LatcdCurrentManifest current = {0};
        g_assert_cmpint(current_manifest_read(&config, hex, &current), ==, 0);
        char *published = g_build_filename(directory, current.module, NULL);
        g_assert_cmpint(lat_aot_v2_module_validate_tbset_file(published, delta,
            error, sizeof(error)), ==, 0);
        g_assert_cmpint(info.tb_count, ==, count);
        current_manifest_clear(&current);
        g_free(published);
    } else {
        g_assert_cmpint(result, ==, -1);
        g_assert_nonnull(strstr(response.message,
            mode == 6 ? "not fully covered" : "export limit"));
        g_assert_cmpstr(before, ==, after);
        g_assert_true(g_file_test(old, G_FILE_TEST_IS_REGULAR));
    }
    if (mode == 3) {
        g_assert_false(g_file_test(calls, G_FILE_TEST_EXISTS));
    } else {
        gchar *call_text;
        g_assert_true(g_file_get_contents(calls, &call_text, NULL, NULL));
        g_assert_cmpstr(call_text, ==, mode < 4 ? "base=1 keys=1\n" :
            "base=1 keys=1\nbase=0 keys=3\n");
        g_free(call_text);
    }
    g_free(before);
    g_free(after);
    remove_fixture_tree(directory);
    g_free(partial);
    g_free(manifest);
    g_free(calls);
    g_free(marker);
    g_free(delta);
    g_free(input);
    g_free(native);
    g_free(source);
    g_free(old);
    g_free(input_name);
    g_free(native_name);
    g_free(old_name);
    g_free(temporary);
    g_free(directory);
}

static void test_compiler_file_limit(void)
{
    const uint64_t size = UINT64_C(3) << 30;
    const uint64_t limit = UINT64_C(2) << 30;
    g_assert_cmpuint(LATCD_DEFAULT_FILE_SIZE, ==, UINT64_MAX);
    for (unsigned limited = 0; limited < 2; limited++) {
        pid_t child = fork();
        g_assert_cmpint(child, >=, 0);
        if (!child) {
            struct rlimit before, after;
            g_assert_cmpint(getrlimit(RLIMIT_FSIZE, &before), ==, 0);
            LatcdConfig config = {
                .cpu_seconds = LATCD_DEFAULT_CPU_SECONDS,
                .address_space_limit = LATCD_DEFAULT_ADDRESS_SPACE,
                .file_size_limit = limited ? limit : LATCD_DEFAULT_FILE_SIZE,
                .open_files = LATCD_DEFAULT_OPEN_FILES,
            };
            compiler_limits(&config);
            g_assert_cmpint(getrlimit(RLIMIT_FSIZE, &after), ==, 0);
            g_assert_cmpuint(after.rlim_cur, ==,
                             limited ? MIN(before.rlim_cur, limit) : before.rlim_cur);
            g_assert_cmpuint(after.rlim_max, ==,
                             limited ? MIN(before.rlim_max, limit) : before.rlim_max);
            int fd = memfd_create("latcd-large-file-test", MFD_CLOEXEC);
            g_assert_cmpint(fd, >=, 0);
            signal(SIGXFSZ, SIG_IGN);
            int rc = ftruncate(fd, size);
            if (after.rlim_cur >= size) {
                g_assert_cmpint(rc, ==, 0);
            } else {
                g_assert_cmpint(rc, ==, -1);
                g_assert_cmpint(errno, ==, EFBIG);
            }
            close(fd);
            _exit(0);
        }
        int status;
        g_assert_cmpint(waitpid(child, &status, 0), ==, child);
        g_assert_true(WIFEXITED(status));
        g_assert_cmpint(WEXITSTATUS(status), ==, 0);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && (!strcmp(argv[1], "build-id") ||
                     !strcmp(argv[1], "--latc-build-id"))) {
        puts(LATC_BUILD_ID);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "compress-native")) {
        char error[256] = {0};
        int input = open(argv[2], O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        g_assert_cmpint(input, >=, 0);
        char *staged = NULL;
        LatcdNativeIdentity identity;
        g_assert_cmpint(compress_native_fd(input, UINT64_MAX, argv[3],
            &staged, &identity, error, sizeof(error)), ==, 0);
        close(input);
        g_assert_cmpint(rename(staged, argv[4]), ==, 0);
        printf("raw=%" PRIu64 " file=%" PRIu64 " raw_sha=%s file_sha=%s\n",
               identity.raw_size, identity.file_size, identity.raw_sha256,
               identity.file_sha256);
        g_free(staged);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "decompress-native")) {
        char error[256] = {0};
        int input = open(argv[2], O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        g_assert_cmpint(input, >=, 0);
        LatcdNativeZstdHeader header;
        g_assert_cmpint(native_zstd_header_read(input, &header, error,
            sizeof(error)), ==, 0);
        char digest[65];
        digest_hex(header.raw_sha256, digest);
        char *snapshot = NULL;
        g_assert_cmpint(snapshot_zstd_native_fd(input, header.raw_size, digest,
            UINT64_MAX, argv[3], &snapshot, error, sizeof(error)), ==, 0);
        close(input);
        g_assert_cmpint(rename(snapshot, argv[4]), ==, 0);
        printf("raw=%" PRIu64 " raw_sha=%s\n", header.raw_size, digest);
        g_free(snapshot);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "compile-module")) {
        char *marker = g_strconcat(argv[2], ".mode", NULL);
        char *partial = NULL;
        gchar *mode_text = NULL;
        if (g_file_get_contents(marker, &mode_text, NULL, NULL)) {
            const char *input = NULL;
            for (int i = 3; i + 1 < argc; i++) {
                if (!strcmp(argv[i], "--tbset")) input = argv[i + 1];
            }
            LatTbKeySet keys;
            char error[256];
            g_assert_nonnull(input);
            g_assert_cmpint(lat_tb_key_set_read_file(input, NULL, &keys,
                error, sizeof(error)), ==, 0);
            char *calls = g_strconcat(argv[2], ".calls", NULL);
            char *record = g_strdup_printf("base=%d keys=%zu\n",
                getenv("LATC_NATIVE_BASE") != NULL, keys.count);
            int fd = g_open(calls, O_WRONLY | O_CREAT | O_APPEND, 0600);
            g_assert_cmpint(fd, >=, 0);
            g_assert_cmpint(write(fd, record, strlen(record)), ==, strlen(record));
            g_assert_cmpint(close(fd), ==, 0);
            lat_tb_key_set_destroy(&keys);
            unsigned mode = (unsigned)strtoul(mode_text, NULL, 0);
            g_free(record);
            g_free(calls);
            g_free(mode_text);
            bool base = getenv("LATC_NATIVE_BASE") != NULL;
            if ((mode == 5 && base) || (mode == 6 && !base)) {
                partial = g_strconcat(argv[2], ".partial", NULL);
            }
            if (mode == 1 || ((mode == 4 || mode == 6) && base)) {
                g_free(marker);
                return 3;
            }
        }
        g_free(marker);
        gchar *data = NULL;
        gsize size = 0;
        g_assert_true(g_file_get_contents(partial ? partial : argv[2],
                                          &data, &size, NULL));
        g_free(partial);
        g_assert_true(g_file_set_contents(argv[4], data, size, NULL));
        g_assert_cmpint(g_chmod(argv[4], 0444), ==, 0);
        g_assert_true(g_file_set_contents(getenv("LATC_NATIVE_OUTPUT"),
                                          "native", 6, NULL));
        g_free(data);
        return 0;
    }
    test_compiler_file_limit();
    test_pe_snapshots();
    test_compressed_native_storage();
    test_two_file_recovery();
    test_publish_snapshot_compression(argv[0]);
    test_publication_cleanup();
    char error[256] = {0}, hex[65];
    uint8_t digest[32];
    memset(digest, 0x11, sizeof(digest));
    digest_hex(digest, hex);
    char *directory = g_dir_make_tmp("latcd-coverage-XXXXXX", NULL);
    g_assert_nonnull(directory);
    char *temporary = g_build_filename(directory, ".tmp", NULL);
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    char *old_name = g_strdup_printf("%s.so", hex);
    char *new_name = g_strdup_printf("%s-new.so", hex);
    char *native_name = g_strdup_printf("%s-old.native", hex);
    char *tbset_name = g_strdup_printf("%s-old.tbset", hex);
    char *tbset_path = g_build_filename(directory, tbset_name, NULL);
    g_assert_true(g_file_set_contents(tbset_path, "fixture", 7, NULL));
    g_assert_cmpint(g_chmod(tbset_path, 0444), ==, 0);
    char *old_path = g_build_filename(directory, old_name, NULL);
    char *native_path = g_build_filename(directory, native_name, NULL);
    g_assert_true(g_file_set_contents(native_path, "native", 6, NULL));
    g_assert_cmpint(g_chmod(native_path, 0444), ==, 0);
    char *new_path = g_build_filename(directory, new_name, NULL);
    char *input = g_build_filename(directory, "incoming.tbset", NULL);
    char *manifest = g_strdup_printf("%s/%s.current", directory, hex);
    LatcdConfig config = {.cache_dir = directory, .compiler = argv[0],
        .runner = argv[0], .runtime_dir = directory, .workers = 1,
        .cpu_seconds = 20, .open_files = 128,
        .max_cache_bytes = UINT64_C(1073741824),
        .address_space_limit = RLIM_INFINITY, .file_size_limit = RLIM_INFINITY};
    LatAotTbV2 keys[] = {{.guest_rva = 0x100, .flags = 3},
                         {.guest_rva = 0x200, .flags = 3},
                         {.guest_rva = 0x300, .flags = 3}};
    daemon_fixture(old_path, keys, 2);
    daemon_fixture(new_path, keys + 1, 2);
    LatAotModuleInfoV2 info;
    g_assert_cmpint(lat_aot_v2_module_inspect_file(old_path, &info,
                                                 error, sizeof(error)), ==, 0);
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, hex, old_name, native_name,
        tbset_name, &info, 1, true, error, sizeof(error)), ==, 0);
    LatcdCurrentManifest paired = {0};
    g_assert_cmpint(current_manifest_read(&config, hex, &paired), ==, 0);
    char *pair_native = NULL, *pair_module = NULL;
    g_assert_nonnull(paired.module_sha256);
    g_assert_nonnull(paired.native_sha256);
    hook_read_path = native_path;
    read_hook = assert_unlocked_read;
    g_assert_cmpint(snapshot_current_pair(&config, &paired, digest, temporary,
        &pair_native, &pair_module, error, sizeof(error)), ==, 0);
    g_assert_nonnull(pair_native);
    g_assert_nonnull(pair_module);
    g_unlink(pair_native);
    g_unlink(pair_module);
    g_clear_pointer(&pair_native, g_free);
    g_clear_pointer(&pair_module, g_free);
    paired.native_sha256[0] = paired.native_sha256[0] == '0' ? '1' : '0';
    g_assert_cmpint(snapshot_current_pair(&config, &paired, digest, temporary,
        &pair_native, &pair_module, error, sizeof(error)), ==, -1);
    g_assert_nonnull(strstr(error, "snapshot mismatch"));
    g_assert_null(pair_native);
    g_assert_null(pair_module);
    g_clear_pointer(&paired.native_sha256, g_free);
    g_assert_cmpint(snapshot_current_pair(&config, &paired, digest, temporary,
        &pair_native, &pair_module, error, sizeof(error)), ==, -1);
    g_clear_pointer(&paired.module_sha256, g_free);
    g_assert_cmpint(snapshot_current_pair(&config, &paired, digest, temporary,
        &pair_native, &pair_module, error, sizeof(error)), ==, 0);
    g_assert_null(pair_native); /* Historical manifest cannot enable dedup. */
    g_assert_null(pair_module);
    current_manifest_clear(&paired);
    /* Hashing must release the lock, but a concurrent current replacement
     * must prevent the delayed publisher from rolling the manifest back. */
    gchar *selected_manifest = NULL;
    g_assert_true(g_file_get_contents(manifest, &selected_manifest, NULL, NULL));
    hook_path = manifest;
    hook_read_path = native_path;
    hook_contents = "{\"concurrent\":true}\n";
    hook_mutate = false;
    read_hook = replace_during_read;
    g_assert_cmpint(publish_current_index(&config, hex, old_name, native_name,
        tbset_name, &info, 2, true, error, sizeof(error)), ==, -1);
    g_assert_nonnull(strstr(error, "changed during digest"));
    gchar *concurrent_manifest = NULL;
    g_assert_true(g_file_get_contents(manifest, &concurrent_manifest, NULL, NULL));
    g_assert_cmpstr(concurrent_manifest, ==, hook_contents);
    g_free(concurrent_manifest);
    g_assert_true(g_file_set_contents(manifest, selected_manifest, -1, NULL));
    g_free(selected_manifest);
    read_hook = assert_unlocked_read;
    g_assert_cmpint(publish_current_index(&config, hex, old_name, native_name,
        tbset_name, &info, 1, true, error, sizeof(error)), ==, 0);
    char *historical_name = g_strdup_printf("%s-historical.so", hex);
    char *historical_path = g_build_filename(directory, historical_name, NULL);
    daemon_fixture(historical_path, keys, 2);
    g_assert_cmpint(publish_current_index(&config, hex, historical_name, native_name,
        tbset_name, &info, 1, false, error, sizeof(error)), ==, 0);
    g_assert_cmpint(current_manifest_read(&config, hex, &paired), ==, 0);
    g_assert_null(paired.module_sha256);
    g_assert_null(paired.native_sha256);
    current_manifest_clear(&paired);
    g_assert_cmpint(publish_current_index(&config, hex, old_name, native_name,
        tbset_name, &info, 1, true, error, sizeof(error)), ==, 0);
    g_unlink(historical_path);
    g_free(historical_name);
    g_free(historical_path);
    gchar *before = NULL, *after = NULL;
    g_assert_true(g_file_get_contents(manifest, &before, NULL, NULL));
    g_assert_cmpint(publish_current_index(&config, hex, new_name, native_name,
        tbset_name, &info, 2, true, error, sizeof(error)), ==, -1);
    g_assert_nonnull(strstr(error, "replacement loses module coverage"));
    g_assert_true(g_file_get_contents(manifest, &after, NULL, NULL));
    g_assert_cmpstr(before, ==, after);
    pthread_mutex_unlock(&cache_lock);
    g_free(after);

    LatTbKey requested = {.guest_rva = 0x300, .flags = 3};
    LatTbKeySet incoming = {.keys = &requested, .count = 1, .sequence = 7};
    memcpy(incoming.source_sha256, digest, 32);
    int fd = open(input, O_RDWR | O_CREAT | O_EXCL, 0600);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(lat_tb_key_set_write_fd(fd, &incoming, error, sizeof(error)), ==, 0);
    close(fd);
    char *retained = NULL;
    g_assert_cmpint(preserve_current_keys(&config, hex, digest, input, temporary,
        &retained, error, sizeof(error)), ==, 0);
    g_assert_nonnull(retained);
    LatTbKeySet complete = {0};
    g_assert_cmpint(lat_tb_key_set_read_file(retained, digest, &complete,
        error, sizeof(error)), ==, 0);
    g_assert_cmpuint(complete.count, ==, 3);
    for (size_t i = 0; i < complete.count; i++) {
        g_assert_cmpuint(complete.keys[i].guest_rva, ==, (i + 1) * 0x100);
    }
    lat_tb_key_set_destroy(&complete);
    /* A cached candidate covers the request but omits an unobserved old TB. */
    gchar *input_data = NULL;
    gsize input_size = 0;
    g_assert_true(g_file_get_contents(input, &input_data, &input_size, NULL));
    char *input_sha = lat_file_digest_hex((guchar *)input_data, input_size);
    char *hit_name = g_strdup_printf("%s-%s.so", hex, input_sha);
    char *hit_native_name = g_strdup_printf("%s-%s.native", hex, input_sha);
    char *hit_tbset_name = g_strdup_printf("%s-%s.tbset", hex, input_sha);
    char *hit = g_build_filename(directory, hit_name, NULL);
    char *hit_native = g_build_filename(directory, hit_native_name, NULL);
    char *hit_tbset = g_build_filename(directory, hit_tbset_name, NULL);
    daemon_fixture(hit, keys + 1, 2);
    g_assert_true(g_file_set_contents(hit_native, "native", 6, NULL));
    g_assert_true(g_file_set_contents(hit_tbset, input_data, input_size, NULL));
    LatcdResponseV2 response = {0};
    g_assert_cmpint(publish_snapshot(&config, 0, "unused-snapshot", input,
        input, false, digest, 2, &response, NULL), ==, -1);
    g_assert_nonnull(strstr(response.message, "replacement loses module coverage"));
    g_assert_true(g_file_get_contents(manifest, &after, NULL, NULL));
    g_assert_cmpstr(before, ==, after);
    g_free(after);
    g_assert_true(g_file_test(old_path, G_FILE_TEST_IS_REGULAR));
    g_assert_true(g_file_test(hit, G_FILE_TEST_IS_REGULAR));
    g_unlink(hit);
    g_unlink(hit_native);
    g_unlink(hit_tbset);
    g_free(hit);
    g_free(hit_native);
    g_free(hit_tbset);
    g_free(hit_name);
    g_free(hit_native_name);
    g_free(hit_tbset_name);
    g_free(input_sha);
    g_free(input_data);
    daemon_fixture(new_path, keys, 3);
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, hex, new_name, native_name,
        tbset_name, &info, 2, true, error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    g_assert_true(g_file_get_contents(manifest, &after, NULL, NULL));
    g_assert_nonnull(strstr(after, new_name));
    g_assert_cmpstr(before, !=, after);
    g_free(before);
    before = after;

    /* A missing native forces recompilation of an unchanged generation.
     * Failure after staging must not remove the current module or manifest. */
    daemon_fixture(old_path, keys, 3);
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, hex, old_name, native_name,
        "", &info, 2, true, error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    g_assert_cmpint(g_unlink(native_path), ==, 0);
    g_free(before);
    g_assert_true(g_file_get_contents(manifest, &before, NULL, NULL));
    char *trigger = g_build_filename(directory, "failpoint", NULL);
    g_assert_true(g_file_set_contents(trigger, "1", 1, NULL));
    setenv("LATCD_TEST_FAIL_BEFORE_MANIFEST", trigger, 1);
    setenv("LATCD_COMPILE_TMPDIR", g_get_tmp_dir(), 1);
    memset(&response, 0, sizeof(response));
    g_assert_cmpint(publish_snapshot(&config, 0, new_path, NULL, NULL,
        false, digest, 3, &response, NULL), ==, -1);
    if (!strstr(response.message, "injected failure"))
        g_printerr("unexpected publish failure: %s\n", response.message);
    g_assert_nonnull(strstr(response.message, "injected failure"));
    g_assert_true(g_file_get_contents(manifest, &after, NULL, NULL));
    g_assert_cmpstr(before, ==, after);
    g_assert_true(g_file_test(old_path, G_FILE_TEST_IS_REGULAR));
    g_free(after);
    unsetenv("LATCD_TEST_FAIL_BEFORE_MANIFEST");
    g_free(trigger);

    /* Neither a cache hit nor a full compile may waive a missing request,
     * even when only one key is missing and all old keys are preserved. */
    requested.guest_rva = 0x400;
    fd = open(input, O_RDWR | O_TRUNC);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(lat_tb_key_set_write_fd(fd, &incoming, error, sizeof(error)), ==, 0);
    close(fd);
    g_assert_true(g_file_get_contents(input, &input_data, &input_size, NULL));
    input_sha = lat_file_digest_hex((guchar *)input_data, input_size);
    hit_name = g_strdup_printf("%s-%s.so", hex, input_sha);
    hit = g_build_filename(directory, hit_name, NULL);
    hit_native = g_strdup_printf("%s/%s-%s.native", directory, hex, input_sha);
    hit_tbset = g_strdup_printf("%s/%s-%s.tbset", directory, hex, input_sha);
    daemon_fixture(hit, keys, 3);
    daemon_fixture(new_path, keys, 3);
    g_assert_true(g_file_set_contents(hit_native, "native", 6, NULL));
    g_assert_true(g_file_set_contents(hit_tbset, input_data, input_size, NULL));
    g_assert_cmpint(publish_snapshot(&config, 0, new_path, input, input,
        false, digest, 4, &response, NULL), ==, -1);
    g_assert_cmpint(response.status, ==, LATCD_STATUS_INVALID_MODULE);
    g_assert_nonnull(strstr(response.message, "not fully covered"));
    g_assert_true(g_file_get_contents(manifest, &after, NULL, NULL));
    g_assert_cmpstr(before, ==, after);
    g_assert_true(g_file_test(old_path, G_FILE_TEST_IS_REGULAR));
    g_free(before);
    g_free(after);
    g_unlink(hit);
    g_unlink(hit_native);
    g_unlink(hit_tbset);
    g_free(hit_name);
    g_free(hit);
    g_free(hit_native);
    g_free(hit_tbset);
    g_free(input_data);
    g_free(input_sha);
    /* Simulate death at the manifest commit, before normal function cleanup. */
    pid_t child = fork();
    g_assert_cmpint(child, >=, 0);
    if (!child) {
        crash_after_manifest = true;
        publish_snapshot(&config, 0, new_path, NULL, NULL,
                          false, digest, 5, &response, NULL);
        _exit(99);
    }
    int child_status = 0;
    g_assert_cmpint(waitpid(child, &child_status, 0), ==, child);
    g_assert_true(WIFEXITED(child_status));
    g_assert_cmpint(WEXITSTATUS(child_status), ==, 88);
    LatcdCurrentManifest committed = {0};
    g_assert_cmpint(current_manifest_read(&config, hex, &committed), ==, 0);
    char *committed_module = g_build_filename(directory, committed.module, NULL);
    char *committed_native = g_build_filename(directory, committed.native, NULL);
    char *committed_tbset = g_build_filename(directory, committed.tbset, NULL);
    struct stat committed_status;
    g_assert_cmpint(stat(committed_module, &committed_status), ==, 0);
    g_assert_cmpuint(committed_status.st_nlink, ==, 1);
    g_assert_true(cached_module_inspect(committed_module, digest, &info));
    g_assert_cmpint(publish_snapshot(&config, 0, new_path, NULL, NULL,
        false, digest, 6, &response, NULL), ==, 0);
    LatcdCurrentManifest restarted = {0};
    g_assert_cmpint(current_manifest_read(&config, hex, &restarted), ==, 0);
    g_assert_cmpstr(restarted.module, ==, committed.module);
    current_manifest_clear(&restarted);
    if (*committed.tbset) {
        g_unlink(committed_tbset);
    }
    g_unlink(committed_module);
    g_unlink(committed_native);
    g_free(committed_module);
    g_free(committed_native);
    g_free(committed_tbset);
    current_manifest_clear(&committed);
    g_unlink(old_path);
    g_unlink(new_path);
    g_unlink(input);
    g_unlink(retained);
    g_unlink(manifest);
    g_unlink(tbset_path);
    g_rmdir(temporary);
    g_rmdir(directory);
    g_free(retained);
    g_free(manifest);
    g_free(input);
    g_free(new_path);
    g_free(old_path);
    g_free(tbset_name);
    g_free(tbset_path);
    g_free(native_name);
    g_free(native_path);
    g_free(new_name);
    g_free(old_name);
    g_free(temporary);
    g_free(directory);
    for (unsigned mode = 0; mode < 7; mode++) {
        test_incremental_retention(argv[0], mode);
    }
    puts("test-latcd-coverage: PASS");
    return 0;
}
