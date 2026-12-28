#include "qemu/osdep.h"
#include "latc-aot-provider.h"

#include "latc-elf-source.h"
#include "lat-file-digest.h"
#include "lat-tb-key-set.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef TARGET_X86_64

#include "aot.h"
#include "exec/exec-all.h"
#include "lat-aot-v2.h"
#include "latx-config.h"

#include <elf.h>

typedef struct LatcAotProvider {
    bool active;
    int source_fd;
    uint8_t source_digest[32];
    LatcExecRanges ranges;
    LatTbKeySet keys;
    char *source_path;
    uint16_t elf_type;
    uint64_t elf_entry;
    uint64_t preferred_base;
    uint64_t load_bias;
    bool load_bias_set;
} LatcAotProvider;

static LatcAotProvider provider = { .source_fd = -1 };

static int provider_error(char *error, size_t error_size,
                          const char *message)
{
    if (error && error_size) {
        snprintf(error, error_size, "%s", message);
    }
    return -1;
}

static bool parse_digest_hex(const char *text, uint8_t digest[32])
{
    if (!text || strlen(text) != 64) {
        return false;
    }
    for (size_t i = 0; i < 32; i++) {
        int high = g_ascii_xdigit_value(text[i * 2]);
        int low = g_ascii_xdigit_value(text[i * 2 + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        digest[i] = (uint8_t)((high << 4) | low);
    }
    return true;
}

static int digest_source_fd(int fd, uint8_t digest[32],
                            char *error, size_t error_size)
{
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_size <= 0) {
        return provider_error(error, error_size, "invalid source snapshot");
    }
    g_autoptr(LatFileDigest) hash = lat_file_digest_new();
    uint8_t buffer[64 * 1024];
    off_t offset = 0;
    off_t remaining = status.st_size;
    while (remaining > 0) {
        size_t want = remaining < (off_t)sizeof(buffer) ?
            (size_t)remaining : sizeof(buffer);
        ssize_t got;
        do {
            got = pread(fd, buffer, want, offset);
        } while (got < 0 && errno == EINTR);
        if (got <= 0) {
            return provider_error(error, error_size,
                                  "cannot read source snapshot");
        }
        lat_file_digest_update(hash, buffer, (size_t)got);
        offset += got;
        remaining -= got;
    }
    lat_file_digest_get_bytes(hash, digest);
    return 0;
}

static int verify_source_snapshot(int fd, uint8_t digest[32],
                                  char *error, size_t error_size)
{
    if (digest_source_fd(fd, digest, error, error_size)) {
        return -1;
    }
    const char *trusted = getenv("LATC_TRUSTED_SOURCE_BLAKE3_256");
    if (!trusted) {
        return 0;
    }
    uint8_t expected[32];
    if (!parse_digest_hex(trusted, expected) ||
        memcmp(expected, digest, sizeof(expected))) {
        return provider_error(error, error_size,
                              "source snapshot digest mismatch");
    }
    return 0;
}

static int read_source_identity(int fd, uint16_t *type, uint64_t *entry,
                                char *error, size_t error_size)
{
    Elf64_Ehdr header;
    if (pread(fd, &header, sizeof(header), 0) != sizeof(header)) {
        return provider_error(error, error_size,
                              "cannot read source ELF header");
    }
    if (header.e_type != ET_EXEC && header.e_type != ET_DYN) {
        return provider_error(error, error_size,
                              "source ELF must be executable or PIE");
    }
    *type = header.e_type;
    *entry = header.e_entry;
    return 0;
}

static int load_provider_keys(const char *tbset_path,
                              const uint8_t digest[32],
                              LatcAotProvider *state,
                              char *error, size_t error_size)
{
    uint32_t flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;
    if (lat_tb_key_set_read_file_mode(tbset_path, digest, NULL, flags,
                                      &state->keys, error, error_size)) {
        return -1;
    }
    if (!state->keys.count) {
        return provider_error(error, error_size, "TB set is empty");
    }
    for (size_t i = 0; i < state->keys.count; i++) {
        const LatTbKey *key = &state->keys.keys[i];
        if (key->guest_rva > UINT64_MAX - state->preferred_base) {
            return provider_error(error, error_size,
                                  "TB key address overflows");
        }
        uint64_t pc = key->guest_rva + state->preferred_base;
        if (!latc_exec_ranges_contains(&state->ranges, pc)) {
            if (error && error_size) {
                snprintf(error, error_size,
                         "TB key 0x%" PRIx64
                         " is outside executable source sections", pc);
            }
            return -1;
        }
    }
    return 0;
}

static int provider_usage(void)
{
    fprintf(stderr,
            "latc: usage: latx-x86_64 --latc-aot-v2-provider 1 "
            "--source ELF --tbset TBSET --output NATIVE "
            "[--missing MISSING] [--config CONFIG] [-- GUEST_ARGS...]\n");
    return EXIT_FAILURE;
}

static int inject_provider_guest(int *argc, char ***argv,
                                 char *source_path, int guest_start)
{
    char **old = *argv;
    int guest_argc = *argc - guest_start;
    char **next = calloc((size_t)guest_argc + 4, sizeof(*next));
    if (!next) {
        return EXIT_FAILURE;
    }
    int out = 0;
    next[out++] = old[0];
    next[out++] = (char *)"--";
    next[out++] = source_path;
    for (int i = guest_start; i < *argc; i++) {
        next[out++] = old[i];
    }
    next[out] = NULL;
    *argc = out;
    *argv = next;
    return 0;
}

static void discard_provider_state(LatcAotProvider *state)
{
    latc_exec_ranges_destroy(&state->ranges);
    lat_tb_key_set_destroy(&state->keys);
    g_free(state->source_path);
    if (state->source_fd >= 0) {
        close(state->source_fd);
    }
    state->source_fd = -1;
}

static int prepare_provider(int *argc, char ***argv)
{
    const char *source_path = NULL;
    const char *tbset_path = NULL;
    const char *output_path = NULL;
    const char *missing_path = NULL;
    const char *config_path = NULL;
    int guest_start = *argc;
    int i = 3;
    while (i < *argc) {
        if (!strcmp((*argv)[i], "--")) {
            guest_start = i + 1;
            break;
        }
        if (!strcmp((*argv)[i], "--source") ||
            !strcmp((*argv)[i], "--tbset") ||
            !strcmp((*argv)[i], "--output") ||
            !strcmp((*argv)[i], "--missing") ||
            !strcmp((*argv)[i], "--config")) {
            if (++i >= *argc) {
                return provider_usage();
            }
            const char *value = (*argv)[i];
            if (!strcmp((*argv)[i - 1], "--source")) source_path = value;
            else if (!strcmp((*argv)[i - 1], "--tbset")) tbset_path = value;
            else if (!strcmp((*argv)[i - 1], "--output")) output_path = value;
            else if (!strcmp((*argv)[i - 1], "--missing")) missing_path = value;
            else config_path = value;
            i++;
            continue;
        }
        return provider_usage();
    }
    if (!source_path || !*source_path || !tbset_path || !*tbset_path ||
        !output_path || !*output_path) {
        return provider_usage();
    }
    if (getenv("LATC_DISABLE_PRETRANSLATE")) {
        fprintf(stderr, "latc: provider does not allow disabled pretranslation\n");
        return EXIT_FAILURE;
    }

    char error[256] = {0};
    int fd = open(source_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "latc: cannot open source snapshot %s: %s\n",
                source_path, strerror(errno));
        return EXIT_FAILURE;
    }
    LatcAotProvider next = { .source_fd = fd };
    if (verify_source_snapshot(fd, next.source_digest,
                               error, sizeof(error)) ||
        read_source_identity(fd, &next.elf_type, &next.elf_entry,
                             error, sizeof(error)) ||
        latc_source_load_ranges_fd(fd, &next.ranges,
                                   error, sizeof(error)) ||
        latc_source_preferred_base_fd(fd, &next.preferred_base,
                                      error, sizeof(error)) ||
        load_provider_keys(tbset_path, next.source_digest, &next,
                           error, sizeof(error))) {
        fprintf(stderr, "latc: invalid provider input: %s\n", error);
        discard_provider_state(&next);
        return EXIT_FAILURE;
    }
    next.source_path = g_strdup(source_path);
    if (!next.source_path) {
        fprintf(stderr, "latc: cannot allocate provider source path\n");
        discard_provider_state(&next);
        return EXIT_FAILURE;
    }
    if ((config_path &&
         setenv("LATC_TRANSLATION_CONFIG_FROM", config_path, 1)) ||
        (missing_path &&
         setenv("LATC_NATIVE_MISSING_OUT", missing_path, 1)) ||
        setenv("LATX_AOT", "1", 1) ||
        setenv("LATX_AOT_V2", "0", 1) ||
        setenv("LATX_AOT_V2_AUTOSTART", "0", 1) ||
        setenv("LATC_EMIT_AOT", "1", 1) ||
        setenv("LATC_NATIVE_IMAGE_OUT", output_path, 1)) {
        fprintf(stderr, "latc: cannot configure provider environment\n");
        discard_provider_state(&next);
        return EXIT_FAILURE;
    }
    next.active = true;
    provider = next;
    if (inject_provider_guest(argc, argv, provider.source_path, guest_start)) {
        fprintf(stderr, "latc: cannot prepare provider guest arguments\n");
        discard_provider_state(&provider);
        memset(&provider, 0, sizeof(provider));
        provider.source_fd = -1;
        return EXIT_FAILURE;
    }
    return 0;
}

int latc_aot_provider_dispatch(int *argc, char ***argv)
{
    if (*argc < 2 || strcmp((*argv)[1], "--latc-aot-v2-provider")) {
        return -1;
    }
    if (*argc < 3) {
        return provider_usage();
    }
    char *end = NULL;
    unsigned long version = strtoul((*argv)[2], &end, 10);
    if (!end || *end || version != LATC_AOT_PROVIDER_VERSION) {
        fprintf(stderr, "latc: unsupported AOT provider version: %s\n",
                (*argv)[2]);
        return EXIT_FAILURE;
    }
    return prepare_provider(argc, argv);
}

bool latc_aot_provider_active(void)
{
    return provider.active;
}

bool latc_aot_provider_source_is_fd(int fd)
{
    if (!provider.active || provider.source_fd < 0 || fd < 0) {
        return false;
    }
    struct stat candidate, source;
    return !fstat(fd, &candidate) && !fstat(provider.source_fd, &source) &&
        candidate.st_dev == source.st_dev && candidate.st_ino == source.st_ino;
}

bool latc_aot_provider_program_address(uint64_t guest_pc)
{
    if (!provider.active || !provider.load_bias_set ||
        guest_pc < provider.load_bias) {
        return false;
    }
    return latc_exec_ranges_contains(&provider.ranges,
                                     guest_pc - provider.load_bias);
}

void latc_aot_export_pretranslate(struct CPUState *cpu, uint64_t guest_entry)
{
    if (!provider.active) {
        return;
    }
    if (!cpu) {
        return;
    }
    uint64_t load_bias = 0;
    if (provider.elf_type == ET_DYN) {
        if (guest_entry < provider.elf_entry) {
            fprintf(stderr, "latc: invalid provider ELF load bias\n");
            exit(EXIT_FAILURE);
        }
        load_bias = guest_entry - provider.elf_entry;
    }
    provider.load_bias = load_bias;
    provider.load_bias_set = true;
    uint32_t cflags = curr_cflags(cpu);
    for (size_t i = 0; i < provider.keys.count; i++) {
        const LatTbKey *key = &provider.keys.keys[i];
        if (key->guest_rva > UINT64_MAX - provider.preferred_base) {
            fprintf(stderr, "latc: provider TB key address overflows\n");
            exit(EXIT_FAILURE);
        }
        uint64_t preferred_pc = key->guest_rva + provider.preferred_base;
        if (!latc_exec_ranges_contains(&provider.ranges, preferred_pc) ||
            preferred_pc > UINT64_MAX - load_bias) {
            fprintf(stderr, "latc: provider TB key is outside executable ranges\n");
            exit(EXIT_FAILURE);
        }
        uint32_t tb_cflags = cflags & ~CF_PARALLEL;
        if (key->flags & LAT_AOT_TB_PARALLEL) {
            tb_cflags |= CF_PARALLEL;
        }
        aot_compile_key_add(preferred_pc + load_bias, tb_cflags,
                            IS_CODE64 | IS_AOT_BOUNDED);
    }
}

bool latc_aot_export_eligible(void)
{
    return provider.active && provider.source_fd >= 0;
}

int latc_aot_export_verified_guest_digest(uint8_t digest[32])
{
    if (!digest) {
        errno = EINVAL;
        return -1;
    }
    if (!provider.active) {
        return 0;
    }
    memcpy(digest, provider.source_digest, sizeof(provider.source_digest));
    return 1;
}

uint64_t latc_aot_export_tb_count(void)
{
    return provider.active ? provider.keys.count : 0;
}

#else

int latc_aot_provider_dispatch(int *argc, char ***argv)
{
    if (*argc >= 2 && !strcmp((*argv)[1], "--latc-aot-v2-provider")) {
        fprintf(stderr, "latc: AOT provider requires x86_64\n");
        return EXIT_FAILURE;
    }
    return -1;
}

bool latc_aot_provider_active(void)
{
    return false;
}

bool latc_aot_provider_source_is_fd(int fd)
{
    return false;
}

bool latc_aot_provider_program_address(uint64_t guest_pc)
{
    return false;
}

void latc_aot_export_pretranslate(struct CPUState *cpu, uint64_t guest_entry)
{
    (void)cpu;
    (void)guest_entry;
}

bool latc_aot_export_eligible(void)
{
    return false;
}

int latc_aot_export_verified_guest_digest(uint8_t digest[32])
{
    (void)digest;
    return 0;
}

uint64_t latc_aot_export_tb_count(void)
{
    return 0;
}

#endif
