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
#include "elf-fixture.h"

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

static LatcdEffectiveConfig test_effective_config(void)
{
    LatcdEffectiveConfig effective = {0};
    LatTranslationConfig config = test_effective_translation_config();
    g_autoptr(GBytes) encoded = NULL;
    g_assert_cmpint(lat_translation_config_encode(&config, &encoded,
                                                  NULL, 0), ==, 0);
    effective.bytes = g_bytes_ref(encoded);
    g_assert_cmpint(lat_translation_config_digest(&config, effective.digest,
                                                  NULL, 0), ==, 0);
    return effective;
}

static GBytes *test_native_image(const LatcdEffectiveConfig *effective,
                                 const uint8_t guest_digest[32],
                                 uint32_t code_size)
{
    g_assert_nonnull(effective);
    g_assert_nonnull(effective->bytes);
    g_assert_cmpuint(code_size, >, 0);
    gsize config_size = 0;
    const uint8_t *config_data = g_bytes_get_data(effective->bytes,
                                                   &config_size);
    size_t guest_size = sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr);
    size_t code_offset = sizeof(LatNativeImageHeaderV2) + guest_size;
    size_t tb_offset = code_offset + code_size;
    size_t relocation_offset = tb_offset + sizeof(LatNativeTbV1);
    size_t pc_map_offset = relocation_offset;
    size_t tu_offset = pc_map_offset;
    size_t payload_size = tu_offset + sizeof(LatNativeTuV1);
    size_t image_size = payload_size + config_size;
    unsigned char *data = g_malloc0(image_size);
    LatNativeImageHeaderV2 *header = (void *)data;
    memcpy(header->magic, LAT_NATIVE_IMAGE_MAGIC, 8);
    header->version = LAT_NATIVE_IMAGE_VERSION;
    header->header_size = sizeof(*header);
    header->flags = LAT_NATIVE_IMAGE_NO_PRECISE_SIGNAL_MAP |
                    LAT_NATIVE_IMAGE_CONFIG_VERIFIED;
    header->guest_entry = 0x401000;
    header->guest_image_offset = sizeof(*header);
    header->guest_image_size = guest_size;
    header->code_offset = code_offset;
    header->code_size = code_size;
    header->tb_table_offset = tb_offset;
    header->tb_count = 1;
    header->relocation_offset = relocation_offset;
    header->relocation_count = 0;
    header->pc_map_offset = pc_map_offset;
    header->pc_map_count = 0;
    header->tu_table_offset = tu_offset;
    header->tu_count = 1;
    memcpy(header->guest_sha256, guest_digest, 32);
    g_strlcpy(header->lat_build_id, LATC_BUILD_ID,
              sizeof(header->lat_build_id));
    memcpy(header->translation_config_sha256, effective->digest, 32);
    header->translation_config_size = config_size;
    header->translation_config_projection = 1;

    Elf64_Ehdr *elf = (void *)(data + header->guest_image_offset);
    memcpy(elf->e_ident, ELFMAG, SELFMAG);
    elf->e_ident[EI_CLASS] = ELFCLASS64;
    elf->e_ident[EI_DATA] = ELFDATA2LSB;
    elf->e_type = ET_EXEC;
    elf->e_machine = EM_X86_64;
    elf->e_entry = header->guest_entry;
    elf->e_phoff = sizeof(*elf);
    elf->e_ehsize = sizeof(*elf);
    elf->e_phentsize = sizeof(Elf64_Phdr);
    elf->e_phnum = 1;
    Elf64_Phdr *phdr = (void *)((unsigned char *)elf + elf->e_phoff);
    phdr->p_type = PT_LOAD;
    phdr->p_flags = PF_R | PF_X;
    phdr->p_vaddr = elf->e_entry;
    phdr->p_memsz = 16;

    LatNativeTbV1 *tb = (void *)(data + tb_offset);
    tb->guest_pc = header->guest_entry;
    tb->code_size = code_size;
    tb->flags = 3;
    tb->tu_index = 0;
    LatNativeTuV1 *tu = (void *)(data + tu_offset);
    tu->code_size = code_size;
    tu->search_offset = code_size;
    tu->config_dependency_version = LAT_TRANSLATION_CONFIG_VERSION;
    tu->config_dependencies = LAT_CONFIG_ALL_BITS;
    memcpy(data + payload_size, config_data, config_size);

    char error[256] = {0};
    g_assert_cmpint(lat_native_image_validate(data, image_size, error,
                                              sizeof(error)), ==, 0);
    return g_bytes_new_take(data, image_size);
}

static void daemon_fixture_digest(const char *path, const LatAotTbV2 *keys,
                                  size_t count,
                                  const uint8_t digest[32]);

static int open_test_tbset(const char *path, const LatTbKeySet *keys);

static void write_native_fixture(const char *path,
                                 const LatcdEffectiveConfig *effective,
                                 const uint8_t guest_digest[32],
                                 uint32_t code_size)
{
    g_autoptr(GBytes) image = test_native_image(effective, guest_digest,
                                                code_size);
    gsize size = 0;
    const void *data = g_bytes_get_data(image, &size);
    g_assert_true(g_file_set_contents(path, data, size, NULL));
    g_assert_cmpint(g_chmod(path, 0444), ==, 0);
}

static void test_two_file_recovery(void)
{
    g_autofree char *cache = g_dir_make_tmp("latcd-two-file-XXXXXX", NULL);
    g_assert_nonnull(cache);
    g_autofree char *guest = g_build_filename(cache, "source", NULL);
    g_autofree char *temporary = g_build_filename(cache, ".tmp", NULL);
    g_autofree char *tbsets = g_build_filename(cache, ".tbsets", NULL);
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(tbsets, 0700), ==, 0);
    unsigned char x86[LAT_AOT_TEST_FILE_SIZE] = {0};
    lat_aot_test_build_elf(x86);
    ((Elf64_Ehdr *)(void *)x86)->e_machine = EM_X86_64;
    g_assert_true(g_file_set_contents(guest, (const char *)x86,
                                     sizeof(x86), NULL));
    int source_fd = open(guest, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(source_fd, >=, 0);
    uint8_t digest[32];
    g_assert_cmpint(hash_source(source_fd, sizeof(x86), digest, NULL, 0), ==, 0);
    char source[65], config_hex[65];
    digest_hex(digest, source);
    LatcdEffectiveConfig effective = test_effective_config();
    digest_hex(effective.digest, config_hex);

    g_autofree char *module_name = g_strdup_printf("%s-fixture.so", source);
    g_autofree char *native_name = g_strdup_printf("%s-fixture.native", source);
    g_autofree char *tbset_name = g_strdup_printf("%s-%s.tbset", source,
                                                    config_hex);
    g_autofree char *module = g_build_filename(cache, module_name, NULL);
    g_autofree char *native = g_build_filename(cache, native_name, NULL);
    g_autofree char *published_tbset = g_build_filename(cache, tbset_name,
                                                        NULL);
    g_autofree char *known_name = g_strdup_printf("%s.tbset", source);
    g_autofree char *known_tbset = g_build_filename(tbsets, known_name, NULL);
    g_autofree char *manifest = g_strdup_printf("%s/%s.current", cache, source);
    LatAotTbV2 keys[] = {
        {.guest_rva = 0x400, .flags = 3},
        {.guest_rva = 0x410, .flags = 3},
    };
    daemon_fixture_digest(module, keys, G_N_ELEMENTS(keys), digest);
    write_native_fixture(native, &effective, digest, 64);

    LatTbKey requested = {.guest_rva = 0x400, .flags = 3};
    LatTbKeySet known = {.keys = &requested, .count = 1, .sequence = 71};
    memcpy(known.source_sha256, digest, 32);
    int tbset_fd = open_test_tbset(published_tbset, &known);
    int copy_fd = open(known_tbset, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                       0600);
    g_assert_cmpint(copy_fd, >=, 0);
    g_assert_cmpint(lat_tb_key_set_write_fd(copy_fd, &known, NULL, 0), ==, 0);
    close(copy_fd);
    g_assert_cmpint(g_chmod(known_tbset, 0444), ==, 0);

    LatcdConfig config = {.cache_dir = cache, .x86_rootfs = cache,
                          .max_input = sizeof(x86),
                          .file_size_limit = UINT64_MAX};
    LatAotModuleInfoV2 info;
    char error[256] = {0};
    g_assert_cmpint(lat_aot_v2_module_inspect_file(module, &info,
                                                  error, sizeof(error)), ==, 0);
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, source, module_name,
        native_name, tbset_name, &info, 71, true, error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    LatcdCurrentManifest current = {0};
    g_assert_cmpint(current_manifest_read(&config, source, &current), ==, 0);
    g_assert_cmpstr(current.config_sha256, ==, config_hex);
    current_manifest_clear(&current);

    LatcdService service = {
        .config = &config,
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .source_states = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free),
    };
    load_persisted_source_states(&service);
    LatcdSourceState *state = g_hash_table_lookup(service.source_states, source);
    g_assert_nonnull(state);
    g_assert_cmpuint(state->accepted_sequence, ==, 71);
    g_assert_cmpuint(state->runtime_accepted_sequence, ==, 71);
    g_assert_cmpuint(state->published_sequence, ==, 71);
    g_assert_cmpuint(service.next_sequence, ==, 71);

    uint64_t sequence = 0;
    g_assert_true(configured_cache_hit(&config, digest, &effective,
                                       tbset_fd, &sequence));
    g_assert_cmpuint(sequence, ==, 71);

    LatTranslationConfig alternate = test_effective_translation_config();
    alternate.values[LAT_CONFIG_CVT_OPT] = 1;
    int alternate_fd = effective_config_fd(&alternate, true);
    LatcdResponseV2 reply;
    response_init(&reply, 1);
    LatcdEffectiveConfig decoded = {0};
    g_assert_cmpint(configured_request_identity(alternate_fd, &decoded,
                                                &reply), ==, 0);
    g_assert_false(configured_cache_hit(&config, digest, &decoded,
                                        tbset_fd, &sequence));
    g_clear_pointer(&decoded.bytes, g_bytes_unref);
    close(alternate_fd);

    LatTranslationConfig unsealed_config = test_effective_translation_config();
    int unsealed = effective_config_fd(&unsealed_config, false);
    response_init(&reply, 2);
    g_assert_cmpint(configured_request_identity(unsealed, &decoded, &reply),
                    ==, -1);
    g_assert_cmpint(reply.status, ==, LATCD_STATUS_BAD_REQUEST);
    close(unsealed);
    LatTranslationConfig incomplete_config = test_effective_translation_config();
    incomplete_config.compatibility_complete = false;
    int incomplete = effective_config_fd(&incomplete_config, true);
    response_init(&reply, 3);
    g_assert_cmpint(configured_request_identity(incomplete, &decoded, &reply),
                    ==, -1);
    g_assert_cmpint(reply.status, ==, LATCD_STATUS_BAD_REQUEST);
    close(incomplete);

    LatcdRequestV2 request = {.operation = LATCD_OP_SUBMIT_KEYS, .request_id = 4};
    response_init(&reply, 4);
    g_assert_cmpint(service_queue_request_configured(
        &service, source_fd, tbset_fd, &request, NULL, NULL, &reply), ==, -1);
    g_assert_cmpint(reply.status, ==, LATCD_STATUS_INVALID_MODULE);

    close(tbset_fd);
    close(source_fd);
    g_hash_table_destroy(service.source_states);
    g_clear_pointer(&effective.bytes, g_bytes_unref);
    g_assert_cmpint(g_unlink(manifest), ==, 0);
    g_assert_cmpint(g_unlink(known_tbset), ==, 0);
    g_assert_cmpint(g_unlink(published_tbset), ==, 0);
    g_assert_cmpint(g_unlink(native), ==, 0);
    g_assert_cmpint(g_unlink(module), ==, 0);
    g_assert_cmpint(g_unlink(guest), ==, 0);
    g_assert_cmpint(g_rmdir(tbsets), ==, 0);
    g_assert_cmpint(g_rmdir(temporary), ==, 0);
    g_assert_cmpint(g_rmdir(cache), ==, 0);
}

static void daemon_fixture_digest(const char *path, const LatAotTbV2 *keys,
                                  size_t count, const uint8_t digest[32])
{
    write_module(path, keys, count, 0);
    gchar *data = NULL;
    gsize size = 0;
    g_assert_true(g_file_get_contents(path, &data, &size, NULL));
    LatAotNoteV2 *note = (void *)(data + LAT_AOT_TEST_NOTE_OFFSET + 16);
    memcpy(note->source_sha256, digest, 32);
    expected_codegen_id(note->codegen_id);
    g_assert_true(g_file_set_contents(path, data, size, NULL));
    g_assert_cmpint(g_chmod(path, 0444), ==, 0);
    g_free(data);
}

static void daemon_fixture(const char *path, const LatAotTbV2 *keys, size_t count)
{
    uint8_t digest[32];
    memset(digest, 0x11, sizeof(digest));
    daemon_fixture_digest(path, keys, count, digest);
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
    if (g_unlink(path) && errno != ENOENT) {
        g_assert_not_reached();
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(lat_tb_key_set_write_fd(fd, keys, error, sizeof(error)), ==, 0);
    g_assert_cmpint(fchmod(fd, 0444), ==, 0);
    g_assert_cmpint(close(fd), ==, 0);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(fd, >=, 0);
    return fd;
}

static void test_elf_snapshots(void)
{
    char *directory = g_dir_make_tmp("latcd-elf-snapshot-XXXXXX", NULL);
    g_assert_nonnull(directory);
    char *source = g_build_filename(directory, "source.elf", NULL);
    char *input = g_build_filename(directory, "input.tbset", NULL);
    uint8_t file[LAT_AOT_TEST_FILE_SIZE], expected[32], digest[32], hashed[32];
    lat_aot_test_build_elf(file);
    ((Elf64_Ehdr *)(void *)file)->e_machine = EM_X86_64;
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
        &snapshot, digest, &identity, error, sizeof(error)), ==, 0);
    g_assert_cmpmem(digest, sizeof(digest), expected, sizeof(expected));
    g_assert_true(metadata_equal(&identity, &original));
    gchar *contents = NULL;
    gsize size = 0;
    g_assert_true(g_file_get_contents(snapshot, &contents, &size, NULL));
    g_assert_cmpmem(contents, size, file, sizeof(file));
    g_free(contents);
    g_assert_cmpint(hash_source(source_fd, sizeof(file), hashed,
                                error, sizeof(error)), ==, 0);
    g_assert_cmpmem(hashed, sizeof(hashed), expected, sizeof(expected));

    LatTbKey valid[] = {{.guest_rva = 0x100, .flags = 3},
                        {.guest_rva = 0x7ff, .flags = 3}};
    LatTbKeySet keys = {.keys = valid, .count = G_N_ELEMENTS(valid), .sequence = 7};
    memcpy(keys.source_sha256, digest, sizeof(digest));
    int input_fd = open_test_tbset(input, &keys);
    char *key_snapshot = NULL;
    g_assert_cmpint(snapshot_tbset(input_fd, snapshot, directory, digest,
                          &key_snapshot, error, sizeof(error)), ==, 0);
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

    int submitted = memfd_create("elf-submission", MFD_CLOEXEC);
    g_assert_cmpint(submitted, >=, 0);
    g_assert_cmpint(lat_tb_key_set_write_fd(submitted, &keys, error,
        sizeof(error)), ==, 0);
    struct stat submitted_stat;
    g_assert_cmpint(fstat(submitted, &submitted_stat), ==, 0);
    static const uint8_t trailer[4] = {1, 2, 3, 4};
    g_assert_cmpint(pwrite(submitted, trailer, sizeof(trailer),
                           submitted_stat.st_size), ==, sizeof(trailer));
    g_assert_cmpint(lat_tb_key_set_read_fd(submitted, digest, &captured,
        error, sizeof(error)), ==, -1);
    g_assert_cmpint(snapshot_tbset(submitted, snapshot, directory, digest,
                          &key_snapshot, error, sizeof(error)), ==, -1);
    g_assert_null(key_snapshot);
    g_assert_cmpint(close(submitted), ==, 0);

    digest[0] ^= 1;
    g_assert_cmpint(snapshot_tbset(input_fd, snapshot, directory, digest,
                          &key_snapshot, error, sizeof(error)), ==, -1);
    g_assert_null(key_snapshot);
    digest[0] ^= 1;
    g_assert_cmpint(close(input_fd), ==, 0);

    /* TB keys must fall inside executable PT_LOAD segments. */
    static const uint64_t denied[] = {0x800, 0x1000, 0x1700, 0x17ff};
    for (size_t i = 0; i < G_N_ELEMENTS(denied); i++) {
        valid[0].guest_rva = denied[i];
        keys.count = 1;
        input_fd = open_test_tbset(input, &keys);
        g_assert_cmpint(snapshot_tbset(input_fd, snapshot, directory, digest,
            &key_snapshot, error, sizeof(error)), ==, -1);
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
        &snapshot, digest, NULL, error, sizeof(error)), ==, -1);
    g_assert_null(snapshot);
    g_assert_cmpint(close(source_fd), ==, 0);
    remove_fixture_tree(directory);
    g_free(input);
    g_free(source);
    g_free(directory);
    puts("test-latcd-elf-snapshots: PASS source/hash exact-key wrong-SHA nonexec trailer truncated");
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

static void test_native_storage(void)
{
    char *directory = g_dir_make_tmp("latcd-native-XXXXXX", NULL);
    g_assert_nonnull(directory);
    char *temporary = g_build_filename(directory, ".tmp", NULL);
    g_assert_cmpint(g_mkdir(temporary, 0700), ==, 0);
    char error[256] = {0};
    uint8_t digest[32];
    memset(digest, 0x11, sizeof(digest));
    char hex[65];
    digest_hex(digest, hex);
    char *module_name = g_strdup_printf("%s-raw.so", hex);
    char *module_path = g_build_filename(directory, module_name, NULL);
    LatAotTbV2 keys[] = {{.guest_rva = 0x100, .flags = 3},
                         {.guest_rva = 0x200, .flags = 3}};
    daemon_fixture(module_path, keys, G_N_ELEMENTS(keys));
    LatAotModuleInfoV2 info;
    g_assert_cmpint(lat_aot_v2_module_inspect_file(module_path, &info,
        error, sizeof(error)), ==, 0);
    LatcdEffectiveConfig effective = test_effective_config();
    g_autoptr(GBytes) image = test_native_image(&effective, digest, 256 * 1024);
    gsize size = 0;
    const void *bytes = g_bytes_get_data(image, &size);
    char *native_name = g_strdup_printf("%s-raw.native", hex);
    char *native_path = g_build_filename(directory, native_name, NULL);
    g_assert_true(g_file_set_contents(native_path, bytes, size, NULL));
    g_assert_cmpint(g_chmod(native_path, 0444), ==, 0);
    LatcdConfig config = {.cache_dir = directory, .file_size_limit = UINT64_MAX};
    pthread_mutex_lock(&cache_lock);
    g_assert_cmpint(publish_current_index(&config, hex, module_name,
        native_name, "", &info, 1, true, error, sizeof(error)), ==, 0);
    pthread_mutex_unlock(&cache_lock);
    LatcdCurrentManifest manifest = {0};
    g_assert_cmpint(current_manifest_read(&config, hex, &manifest), ==, 0);
    g_assert_cmpuint(manifest.version, ==, 8);
    g_assert_cmpstr(manifest.native, ==, native_name);
    g_assert_cmpuint(manifest.native_size, ==, size);
    g_assert_cmpint(native_manifest_valid(&config, &manifest, error,
        sizeof(error)), ==, 0);
    char *snapshot_native = NULL, *snapshot_module = NULL;
    pthread_mutex_lock(&cache_lock);
    int result = snapshot_current_pair(&config, &manifest, digest, temporary,
        &snapshot_native, &snapshot_module, error, sizeof(error));
    pthread_mutex_unlock(&cache_lock);
    g_assert_cmpint(result, ==, 0);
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
    g_clear_pointer(&snapshot_native, g_free);
    g_clear_pointer(&snapshot_module, g_free);

    g_assert_cmpint(g_chmod(native_path, 0600), ==, 0);
    int corrupt_fd = open(native_path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    g_assert_cmpint(corrupt_fd, >=, 0);
    uint8_t changed = ((const uint8_t *)bytes)[size - 1] ^ 1;
    g_assert_cmpint(pwrite(corrupt_fd, &changed, 1, size - 1), ==, 1);
    g_assert_cmpint(close(corrupt_fd), ==, 0);
    g_assert_cmpint(g_chmod(native_path, 0444), ==, 0);
    g_assert_cmpint(native_manifest_valid(&config, &manifest, error,
        sizeof(error)), ==, -1);
    pthread_mutex_lock(&cache_lock);
    result = snapshot_current_pair(&config, &manifest, digest, temporary,
        &snapshot_native, &snapshot_module, error, sizeof(error));
    pthread_mutex_unlock(&cache_lock);
    g_assert_cmpint(result, ==, -1);
    g_assert_null(snapshot_native);
    g_assert_null(snapshot_module);
    current_manifest_clear(&manifest);
    g_free(native_path);
    g_free(native_name);
    g_free(module_path);
    g_free(module_name);
    g_clear_pointer(&effective.bytes, g_bytes_unref);
    remove_fixture_tree(directory);
    g_free(temporary);
    g_free(directory);
}

static void test_publish_native_snapshot(const char *compiler)
{
    char *directory = g_dir_make_tmp("latcd-native-publish-XXXXXX", NULL);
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
    };
    LatcdEffectiveConfig effective = test_effective_config();
    setenv("LATCD_COMPILE_TMPDIR", temporary, 1);
    LatcdResponseV2 response = {0};
    g_assert_cmpint(publish_snapshot(&config, 0, &effective, module, NULL, NULL,
        digest, 1, false, &response, NULL), ==, 0);
    LatcdCurrentManifest manifest = {0};
    g_assert_cmpint(current_manifest_read(&config, hex, &manifest), ==, 0);
    g_assert_cmpuint(manifest.version, ==, 8);
    g_assert_true(g_str_has_suffix(manifest.native, ".native"));
    char *published_native = g_build_filename(directory, manifest.native, NULL);
    g_assert_true(g_file_test(published_native, G_FILE_TEST_IS_REGULAR));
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
    LatNativeImageHeaderV2 native_header;
    g_assert_cmpint(lat_native_image_inspect_file(snapshot_native, &native_header,
                                                  error, sizeof(error)), ==, 0);
    g_assert_true(native_header.flags & LAT_NATIVE_IMAGE_CONFIG_VERIFIED);
    g_assert_cmpmem(native_header.translation_config_sha256, 32,
                    effective.digest, 32);
    g_free(native_data);
    g_assert_cmpint(g_unlink(snapshot_native), ==, 0);
    g_assert_cmpint(g_unlink(snapshot_module), ==, 0);
    g_free(snapshot_native);
    g_free(snapshot_module);
    current_manifest_clear(&manifest);
    g_clear_pointer(&effective.bytes, g_bytes_unref);
    g_free(published_native);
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
    LatcdEffectiveConfig effective = test_effective_config();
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
    write_native_fixture(native, &effective, digest, 64);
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
    g_assert_cmpint(persisted_manifest_valid(&config, hex, digest,
                                              effective.digest), ==, mode != 3);
    char *manifest = g_strdup_printf("%s/%s.current", directory, hex);
    gchar *before, *after;
    g_assert_true(g_file_get_contents(manifest, &before, NULL, NULL));
    LatcdResponseV2 response = {0};
    int result = publish_snapshot(&config, 0, &effective, source, delta, input,
                                  digest, 7, false, &response, NULL);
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
    g_clear_pointer(&effective.bytes, g_bytes_unref);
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
        const char *trusted = getenv("LATC_TRUSTED_SOURCE_BLAKE3_256");
        uint8_t guest_digest[32];
        g_assert_nonnull(trusted);
        g_assert_cmpint(hex_digest(trusted, guest_digest), ==, 0);
        LatcdEffectiveConfig effective = test_effective_config();
        g_autoptr(GBytes) native = test_native_image(&effective, guest_digest,
                                                     64);
        gsize native_size = 0;
        const void *native_data = g_bytes_get_data(native, &native_size);
        g_assert_true(g_file_set_contents(getenv("LATC_NATIVE_OUTPUT"),
                                          native_data, native_size, NULL));
        g_assert_cmpint(g_chmod(getenv("LATC_NATIVE_OUTPUT"), 0444), ==, 0);
        g_clear_pointer(&effective.bytes, g_bytes_unref);
        g_free(data);
        return 0;
    }
    test_compiler_file_limit();
    test_elf_snapshots();
    test_native_storage();
    test_two_file_recovery();
    test_publish_native_snapshot(argv[0]);
    test_publication_cleanup();
    char error[256] = {0}, hex[65];
    uint8_t digest[32];
    memset(digest, 0x11, sizeof(digest));
    digest_hex(digest, hex);
    LatcdEffectiveConfig effective = test_effective_config();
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
    write_native_fixture(native_path, &effective, digest, 64);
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
    g_assert_nonnull(paired.module_sha256);
    g_assert_nonnull(paired.native_sha256);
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
    g_assert_cmpint(preserve_current_keys(&config, hex, digest, input,
        temporary, &retained, error, sizeof(error)), ==, 0);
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
    write_native_fixture(hit_native, &effective, digest, 64);
    g_assert_true(g_file_set_contents(hit_tbset, input_data, input_size, NULL));
    LatcdResponseV2 response = {0};
    g_assert_cmpint(publish_snapshot(&config, 0, &effective, "unused-snapshot",
        input, input, digest, 2, false, &response, NULL), ==, -1);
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
    g_assert_cmpint(publish_snapshot(&config, 0, &effective, new_path,
        NULL, NULL, digest, 3, false, &response, NULL), ==, -1);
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
    write_native_fixture(hit_native, &effective, digest, 64);
    g_assert_true(g_file_set_contents(hit_tbset, input_data, input_size, NULL));
    g_assert_cmpint(publish_snapshot(&config, 0, &effective, new_path, input,
        input, digest, 4, false, &response, NULL), ==, -1);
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
        publish_snapshot(&config, 0, &effective, new_path, NULL, NULL,
                          digest, 5, false, &response, NULL);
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
    g_assert_true(cached_module_inspect(committed_module, digest,
                                        effective.digest, &info));
    g_assert_cmpint(publish_snapshot(&config, 0, &effective, new_path,
        NULL, NULL, digest, 6, false, &response, NULL), ==, 0);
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
    g_clear_pointer(&effective.bytes, g_bytes_unref);
    for (unsigned mode = 0; mode < 7; mode++) {
        test_incremental_retention(argv[0], mode);
    }
    puts("test-latcd-coverage: PASS");
    return 0;
}
