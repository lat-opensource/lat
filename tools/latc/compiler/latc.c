#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lat-file-digest.h"
#include "cfg-timing.h"
#include "latc-translation-capabilities.h"
#include "tbset.h"
#include "native-image.h"
#include "native-tu-plan.h"
#include "native-tu-audit.h"
#include "module-pack.h"
#include "module-inspect.h"
#include "latc-build-id.h"
#include "lat-translation-config.h"
#include "latcd-protocol.h"

#include <errno.h>
#include <elf.h>
#include <fcntl.h>
#include <glib.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

static void usage(const char *name)
{
    fprintf(stderr, "usage:\n"
            "  %s inspect-native [--json] IMAGE\n", name);
    fprintf(stderr, "  %s mark-native-x86 IMAGE\n", name);
    fprintf(stderr, "  %s merge-native BASE DELTA -o OUTPUT\n", name);
    fprintf(stderr, "  %s plan-native-tus IMAGE SEED_TBSET -o OUTPUT_TBSET\n", name);
    fprintf(stderr, "  %s plan-native-config IMAGE CONFIG -o OUTPUT_TBSET\n", name);
    fprintf(stderr, "  %s prepare-native-migration OLD_NATIVE CONFIG REQUIRED_TBSET"
                    " -o BASE_NATIVE --compile-tbset COMPILE_TBSET [--report FILE]\n",
            name);
    fprintf(stderr, "  %s merge-native-migrated OLD_NATIVE CONFIG REQUIRED_TBSET"
                    " BASE_NATIVE DELTA_NATIVE -o OUTPUT_NATIVE\n", name);
    fprintf(stderr, "  %s extract-native-tus IMAGE REMOVE_TBSET -o OUTPUT_NATIVE\n", name);
    fprintf(stderr, "  %s audit-native-tu-references IMAGE\n", name);
    fprintf(stderr, "  %s audit-native-tu-execution IMAGE\n", name);
    fprintf(stderr, "  %s emit-aot-v2 NATIVE_IMAGE OUTPUT_DIRECTORY"
                    " [X86_IMAGE [TBSET]]\n",
            name);
    fprintf(stderr,
            "  %s compile-module X86_IMAGE -o MODULE --runner RUNNER"
            " --runtime-dir DIRECTORY --tbset FILE\n",
            name);
    fprintf(stderr, "  %s inspect-module [--json] MODULE\n", name);
    fprintf(stderr, "  %s validate-module-tbset MODULE TBSET\n", name);
    fprintf(stderr, "  %s emit-module-tbset MODULE -o TBSET\n", name);
    fprintf(stderr, "  %s missing-module-tbset MODULE TBSET -o DELTA\n", name);
    fprintf(stderr, "  %s validate-native-base MODULE NATIVE_IMAGE\n", name);
    fprintf(stderr, "  %s split-tbset TBSET LEFT RIGHT [SOURCE]\n", name);
    fprintf(stderr, "  %s validate-module-replacement OLD_MODULE NEW_MODULE\n",
            name);
    fprintf(stderr, "  %s build-id\n", name);
    fprintf(stderr, "  %s file-digest FILE...\n", name);
}

static int inspect_native(const char *path, int json)
{
    LatNativeImageHeaderV2 header;
    char error[256] = {0};
    if (lat_native_image_inspect_file(path, &header, error, sizeof(error))) {
        fprintf(stderr, "latc: %s\n", error);
        return 1;
    }
    if (json) {
        char config_digest[65];
        for (size_t i = 0; i < 32; i++) {
            snprintf(config_digest + 2 * i, 3, "%02x",
                     header.translation_config_sha256[i]);
        }
        printf("{\"image\":\"%s\",\"execution_model\":\"lat-native-image\""
               ",\"flags\":%u,\"guest_entry\":%" PRIu64
               ",\"preferred_guest_base\":%" PRIu64
               ",\"guest_size\":%" PRIu64
               ",\"code_size\":%" PRIu64 ",\"tbs\":%" PRIu64
               ",\"relocations\":%" PRIu64 ",\"pc_maps\":%" PRIu64
               ",\"lat_build_id\":\"%s\",\"translation_config_sha256\":\"%s\"}\n",
               path, header.flags, header.guest_entry,
               header.preferred_guest_base, header.guest_image_size,
               header.code_size, header.tb_count, header.relocation_count,
               header.pc_map_count, header.lat_build_id, config_digest);
    } else {
        printf("image=%s\nexecution_model=lat-native-image\n"
               "flags=0x%x\nguest_entry=0x%" PRIx64
               "\npreferred_guest_base=0x%" PRIx64
               "\nguest_size=%" PRIu64
               "\ncode_size=%" PRIu64 "\ntbs=%" PRIu64
               "\nrelocations=%" PRIu64 "\npc_maps=%" PRIu64
               "\nlat_build_id=%s\n",
               path, header.flags, header.guest_entry,
               header.preferred_guest_base, header.guest_image_size,
               header.code_size, header.tb_count, header.relocation_count,
               header.pc_map_count, header.lat_build_id);
    }
    return 0;
}

static void digest_hex(const uint8_t digest[32], char hex[65])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        hex[i * 2] = digits[digest[i] >> 4];
        hex[i * 2 + 1] = digits[digest[i] & 15];
    }
    hex[64] = '\0';
}

static int file_digest(const char *path, uint8_t digest[32],
                       char *error, size_t error_size)
{
    gchar *contents = NULL;
    gsize size = 0;
    GError *gerror = NULL;
    if (!g_file_get_contents(path, &contents, &size, &gerror)) {
        g_snprintf(error, error_size, "cannot read %s: %s", path,
                   gerror ? gerror->message : "unknown error");
        g_clear_error(&gerror);
        return -1;
    }
    LatFileDigest *checksum = lat_file_digest_new();
    lat_file_digest_update(checksum, (const guchar *)contents, size);
    gsize digest_size = 32;
    lat_file_digest_get(checksum, digest, &digest_size);
    lat_file_digest_free(checksum);
    g_free(contents);
    return digest_size == 32 ? 0 : -1;
}

static int print_file_digests(int count, char **paths)
{
    for (int i = 0; i < count; ++i) {
        bool standard_input = !strcmp(paths[i], "-");
        int fd = standard_input ? STDIN_FILENO :
            open(paths[i], O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "latc: cannot open %s: %s\n", paths[i], strerror(errno));
            return 1;
        }
        g_autoptr(LatFileDigest) hash = lat_file_digest_new();
        uint8_t data[64 * 1024];
        for (;;) {
            ssize_t n = read(fd, data, sizeof(data));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) {
                fprintf(stderr, "latc: cannot read %s: %s\n", paths[i], strerror(errno));
                if (!standard_input) close(fd);
                return 1;
            }
            if (!n) break;
            lat_file_digest_update(hash, data, n);
        }
        if (!standard_input) close(fd);
        printf("%s  %s\n", lat_file_digest_get_hex(hash), paths[i]);
    }
    return fflush(stdout) != 0;
}

static int split_tbset(const char *input, const char *left, const char *right,
                        const char *source)
{
    LatTbKeySet keys = {0};
    char error[256] = {0};
    const char *paths[] = {left, right};
    bool created[2] = {false, false};
    uint32_t flags = LAT_AOT_TB_CODE64 | LAT_AOT_TB_PARALLEL;
    int result = source ? latc_tbset_source_flags(source, &flags, error,
                                                  sizeof(error)) : 0;
    if (!result) {
        result = lat_tb_key_set_read_file_mode(input, NULL, NULL, flags, &keys,
                                               error, sizeof(error));
    }
    if (!result && keys.count < 2) {
        snprintf(error, sizeof(error), "TB set cannot be split further");
        result = -1;
    }
    for (unsigned i = 0; !result && i < 2; i++) {
        size_t middle = keys.count / 2;
        LatTbKeySet part = keys;
        part.keys += i ? middle : 0;
        part.count = i ? keys.count - middle : middle;
        int fd = open(paths[i], O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            snprintf(error, sizeof(error), "cannot create split TB set: %s",
                     strerror(errno));
            result = -1;
            break;
        }
        created[i] = true;
        result = lat_tb_key_set_write_fd_mode(fd, &part, flags, error, sizeof(error));
        if (close(fd) && !result) {
            snprintf(error, sizeof(error), "cannot close split TB set: %s",
                     strerror(errno));
            result = -1;
        }
    }
    lat_tb_key_set_destroy(&keys);
    if (result) {
        for (unsigned i = 0; i < 2; i++) {
            if (created[i]) {
                unlink(paths[i]);
            }
        }
        fprintf(stderr, "latc: %s\n", error);
    }
    return result ? 1 : 0;
}

static int inspect_module(const char *path, int json)
{
    LatAotModuleInfoV2 info;
    char error[256] = {0};
    if (lat_aot_v2_module_inspect_file(path, &info, error, sizeof(error))) {
        fprintf(stderr, "latc: %s\n", error);
        return 1;
    }
    char source[65];
    char codegen[65];
    digest_hex(info.note.source_sha256, source);
    digest_hex(info.note.codegen_id, codegen);
    int precise = !!(info.note.module_flags & LAT_AOT_MODULE_PRECISE_PC_MAP);
    int test_only = !!(info.note.module_flags & LAT_AOT_MODULE_M1_TEST_ONLY);
    if (json) {
        printf("{\"module\":\"%s\",\"execution_model\":\"lat-aot-v2\""
               ",\"abi_version\":%u,\"module_flags\":%" PRIu64
               ",\"required_features\":%" PRIu64
               ",\"text_size\":%" PRIu64 ",\"tbs\":%" PRIu64
               ",\"pc_maps\":%" PRIu64
               ",\"precise_pc_map\":%s,\"test_only\":%s"
               ",\"source_sha256\":\"%s\",\"codegen_id\":\"%s\"}\n",
               path, info.note.abi_version, info.note.module_flags,
               info.note.required_features, info.text_size, info.tb_count,
               info.pc_map_count, precise ? "true" : "false",
               test_only ? "true" : "false", source, codegen);
    } else {
        printf("module=%s\nexecution_model=lat-aot-v2\nabi_version=%u"
               "\nmodule_flags=0x%" PRIx64
               "\nrequired_features=0x%" PRIx64
               "\ntext_size=%" PRIu64 "\ntbs=%" PRIu64
               "\npc_maps=%" PRIu64 "\nprecise_pc_map=%s\ntest_only=%s"
               "\nsource_sha256=%s\ncodegen_id=%s\n",
               path, info.note.abi_version, info.note.module_flags,
               info.note.required_features, info.text_size, info.tb_count,
               info.pc_map_count, precise ? "true" : "false",
               test_only ? "true" : "false", source, codegen);
    }
    return 0;
}

static int missing_module_tbset(const char *module, const char *input,
                                 const char *output)
{
    char error[256] = {0};
    LatAotModuleInfoV2 info;
    LatTbKeySet missing = {0};
    int result = lat_aot_v2_module_missing_tbset_file(
        module, input, &info, &missing, error, sizeof(error));
    if (!result) {
        uint8_t expected[32];
        lat_aot_v2_codegen_digest(LATC_BUILD_ID, expected);
        if (memcmp(info.note.codegen_id, expected, sizeof(expected))) {
            snprintf(error, sizeof(error), "module codegen identity mismatch");
            result = -1;
        }
    }
    int fd = -1;
    if (!result) {
        fd = open(output, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            snprintf(error, sizeof(error), "cannot create delta TB set: %s",
                     strerror(errno));
            result = -1;
        } else {
            result = lat_tb_key_set_write_fd_mode(fd, &missing,
                lat_aot_module_tb_flags(info.note.module_flags), error, sizeof(error));
            if (close(fd) && !result) {
                snprintf(error, sizeof(error), "cannot close delta TB set: %s",
                         strerror(errno));
                result = -1;
            }
        }
    }
    if (result) {
        if (fd >= 0) unlink(output);
        fprintf(stderr, "latc: %s\n", error);
    } else {
        printf("missing_tb_keys=%zu\n", missing.count);
    }
    lat_tb_key_set_destroy(&missing);
    return result ? 1 : 0;
}

static int plan_native_tus(const char *image, const char *input,
                            const char *output, bool from_config, bool extract)
{
    g_autofree char *data = NULL;
    gsize size;
    GError *gerror = NULL;
    char error[256] = {0};
    LatTbKeySet seeds = {0}, plan = {0};
    g_autofree void *extracted = NULL;
    size_t extracted_size = 0;
    int fd = -1, result = -1;
    uint64_t changed = 0;
    if (!g_file_get_contents(image, &data, &size, &gerror)) {
        fprintf(stderr, "latc: %s\n", gerror->message);
        g_clear_error(&gerror);
        return 1;
    }
    if (lat_native_image_validate(data, size, error, sizeof(error))) goto out;
    const LatNativeImageHeaderV2 *h = (const void *)data;
    if (strcmp(h->lat_build_id, LATC_BUILD_ID)) {
        snprintf(error, sizeof(error), "native TU plan codegen identity mismatch");
        goto out;
    }
    if (from_config) {
        uint8_t target[LAT_NATIVE_CONFIG_CAPACITY];
        struct stat status;
        int config_fd = open(input, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (config_fd < 0 || fstat(config_fd, &status) ||
            !S_ISREG(status.st_mode) ||
            status.st_size < LAT_TRANSLATION_CONFIG_HEADER_SIZE ||
            status.st_size > (off_t)sizeof(target) ||
            pread(config_fd, target, status.st_size, 0) != status.st_size) {
            snprintf(error, sizeof(error), "cannot read bounded target configuration");
            if (config_fd >= 0) close(config_fd);
            goto out;
        }
        close(config_fd);
        if (lat_native_tu_config_plan(data, size, target, status.st_size, &plan,
                &changed, error, sizeof(error))) goto out;
    } else if (lat_tb_key_set_read_file(input, h->guest_sha256, &seeds,
                   error, sizeof(error)) ||
               lat_native_tu_plan(data, size, &seeds, &plan, error,
                   sizeof(error))) goto out;
    if (extract && lat_native_tu_extract(data, size, &seeds, &extracted,
            &extracted_size, error, sizeof(error))) goto out;
    fd = open(output, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        snprintf(error, sizeof(error), "cannot create TU plan: %s", strerror(errno));
        goto out;
    }
    if (extract) {
        size_t written = 0;
        result = 0;
        while (written < extracted_size) {
            ssize_t count = write(fd, (const uint8_t *)extracted + written,
                                  extracted_size - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { result = -1; break; }
            written += count;
        }
        if (!result && fsync(fd)) result = -1;
        if (result) snprintf(error, sizeof(error), "cannot write extracted native: %s", strerror(errno));
    } else {
        result = lat_tb_key_set_write_fd(fd, &plan, error, sizeof(error));
    }
    if (close(fd) && !result) {
        snprintf(error, sizeof(error), "cannot close TU plan: %s", strerror(errno));
        result = -1;
    }
out:
    if (result) {
        if (fd >= 0) unlink(output);
        fprintf(stderr, "latc: %s\n", error);
    } else {
        printf("affected_tb_keys=%zu\n", plan.count);
        if (from_config) printf("changed_config_fields=0x%" PRIx64 "\n", changed);
    }
    lat_tb_key_set_destroy(&plan);
    lat_tb_key_set_destroy(&seeds);
    return result ? 1 : 0;
}

static int read_bounded_config(const char *path,
                               uint8_t output[LAT_NATIVE_CONFIG_CAPACITY],
                               size_t *output_size, char *error, size_t error_size)
{
    struct stat status;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 || fstat(fd, &status) ||
        !S_ISREG(status.st_mode) || status.st_size <= 0 ||
        status.st_size > (off_t)LAT_NATIVE_CONFIG_CAPACITY) {
        if (fd >= 0) close(fd);
        snprintf(error, error_size, "cannot read bounded target configuration");
        return -1;
    }
    size_t size = (size_t)status.st_size;
    size_t done = 0;
    while (done < size) {
        ssize_t count = pread(fd, output + done, size - done, (off_t)done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            close(fd);
            snprintf(error, error_size, "cannot read bounded target configuration");
            return -1;
        }
        done += (size_t)count;
    }
    close(fd);
    *output_size = size;
    return 0;
}

static int write_exclusive_file(const char *path, const void *data, size_t size,
                                char *error, size_t error_size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        snprintf(error, error_size, "cannot create %s: %s", path, strerror(errno));
        return -1;
    }
    size_t done = 0;
    int result = 0;
    while (done < size) {
        ssize_t count = write(fd, (const uint8_t *)data + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            snprintf(error, error_size, "cannot write %s: %s", path, strerror(errno));
            result = -1;
            break;
        }
        done += (size_t)count;
    }
    if (!result && close(fd)) {
        snprintf(error, error_size, "cannot close %s: %s", path, strerror(errno));
        result = -1;
    } else if (result) {
        close(fd);
    }
    if (result) unlink(path);
    return result;
}

static int write_key_set_exclusive(const char *path, const LatTbKeySet *keys,
                                   char *error, size_t error_size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        snprintf(error, error_size, "cannot create %s: %s", path, strerror(errno));
        return -1;
    }
    int result = lat_tb_key_set_write_fd(fd, keys, error, error_size);
    if (close(fd) && !result) {
        snprintf(error, error_size, "cannot close %s: %s", path, strerror(errno));
        result = -1;
    }
    if (result) unlink(path);
    return result;
}

static void write_reuse_report(const char *path, const char *mode, const char *fallback,
                               const LatNativeTuReuseStats *stats)
{
    if (!path || !*path) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    dprintf(fd, "mode=%s\nfallback=%s\nchanged_fields=0x%" PRIx64
                "\nretained_tus=%" PRIu64 "\naffected_tus=%" PRIu64
                "\nretained_keys=%" PRIu64 "\ncompile_keys=%" PRIu64 "\n",
            mode, fallback, stats->changed_fields, stats->retained_tus,
            stats->affected_tus, stats->retained_keys, stats->compile_keys);
    close(fd);
}

static int prepare_native_migration(const char *old_path,
                                    const char *target_path,
                                    const char *required_path,
                                    const char *base_path,
                                    const char *compile_path,
                                    const char *report_path)
{
    g_autofree char *old_data = NULL;
    gsize old_size = 0;
    GError *gerror = NULL;
    char error[256] = {0};
    LatNativeImageHeaderV2 header;
    uint8_t target[LAT_NATIVE_CONFIG_CAPACITY];
    size_t target_size = 0;
    LatTbKeySet required = {0}, compile = {0};
    LatNativeTuReuseStats stats = {0};
    void *base = NULL;
    size_t base_size = 0;
    int result = 1;
    if (!g_file_get_contents(old_path, &old_data, &old_size, &gerror)) {
        fprintf(stderr, "latc: %s\n",
                gerror ? gerror->message : "cannot read old native image");
        goto out;
    }
    if (lat_native_image_inspect_file(old_path, &header, error, sizeof(error)) ||
        read_bounded_config(target_path, target, &target_size, error, sizeof(error)) ||
        lat_tb_key_set_read_file(required_path, header.guest_sha256, &required,
                                 error, sizeof(error))) {
        fprintf(stderr, "latc: %s\n", error);
        goto out;
    }
    int prepared = lat_native_tu_prepare_reuse_base(
        old_data, old_size, target, target_size, &required,
        &base, &base_size, &compile, &stats, error, sizeof(error));
    if (prepared < 0) {
        fprintf(stderr, "latc: %s\n", error);
        goto out;
    }
    if (prepared == 1) {
        write_reuse_report(report_path, "full", "no_retained_tbs", &stats);
        printf("mode=full fallback=no_retained_tbs changed_fields=0x%" PRIx64
               " retained_keys=0 compile_keys=%" PRIu64 "\n",
               stats.changed_fields, stats.compile_keys);
        result = 3;
        goto out;
    }
    if (write_exclusive_file(base_path, base, base_size, error, sizeof(error)) ||
        write_key_set_exclusive(compile_path, &compile, error, sizeof(error))) {
        fprintf(stderr, "latc: %s\n", error);
        goto out;
    }
    const char *mode = compile.count ? "partial" : "reuse";
    write_reuse_report(report_path, mode, "", &stats);
    printf("mode=%s changed_fields=0x%" PRIx64 " retained_tus=%" PRIu64
           " affected_tus=%" PRIu64 " retained_keys=%" PRIu64
           " compile_keys=%" PRIu64 "\n",
           mode, stats.changed_fields, stats.retained_tus, stats.affected_tus,
           stats.retained_keys, stats.compile_keys);
    result = 0;
out:
    free(base);
    lat_tb_key_set_destroy(&required);
    lat_tb_key_set_destroy(&compile);
    if (gerror) g_error_free(gerror);
    return result;
}

static int merge_reuse_native(const char *old_path, const char *target_path,
                              const char *required_path, const char *base_path,
                              const char *delta_path, const char *output_path)
{
    g_autofree char *old_data = NULL, *base_data = NULL, *delta_data = NULL;
    gsize old_size = 0, base_size = 0, delta_size = 0;
    GError *gerror = NULL;
    char error[256] = {0};
    LatNativeImageHeaderV2 header;
    uint8_t target[LAT_NATIVE_CONFIG_CAPACITY];
    size_t target_size = 0;
    LatTbKeySet required = {0};
    LatNativeTuReuseStats stats = {0};
    void *merged = NULL;
    size_t merged_size = 0;
    int result = 1;
    if (!g_file_get_contents(old_path, &old_data, &old_size, &gerror) ||
        !g_file_get_contents(base_path, &base_data, &base_size, &gerror) ||
        !g_file_get_contents(delta_path, &delta_data, &delta_size, &gerror)) {
        fprintf(stderr, "latc: %s\n",
                gerror ? gerror->message : "cannot read migration input");
        goto out;
    }
    if (lat_native_image_inspect_file(old_path, &header, error, sizeof(error)) ||
        read_bounded_config(target_path, target, &target_size, error, sizeof(error)) ||
        lat_tb_key_set_read_file(required_path, header.guest_sha256, &required,
                                 error, sizeof(error))) {
        fprintf(stderr, "latc: %s\n", error);
        goto out;
    }
    if (lat_native_tu_merge_reuse_delta(
            old_data, old_size, base_data, base_size, delta_data, delta_size,
            target, target_size, &required, &merged, &merged_size, &stats,
            error, sizeof(error))) {
        fprintf(stderr, "latc: %s\n", error);
        goto out;
    }
    if (write_exclusive_file(output_path, merged, merged_size,
                             error, sizeof(error))) {
        fprintf(stderr, "latc: %s\n", error);
        goto out;
    }
    printf("mode=partial changed_fields=0x%" PRIx64 " retained_tus=%" PRIu64
           " affected_tus=%" PRIu64 " retained_keys=%" PRIu64
           " compile_keys=%" PRIu64 "\n",
           stats.changed_fields, stats.retained_tus, stats.affected_tus,
           stats.retained_keys, stats.compile_keys);
    result = 0;
out:
    free(merged);
    lat_tb_key_set_destroy(&required);
    if (gerror) g_error_free(gerror);
    return result;
}

static int compile_module(const char *input, const char *output,
                          const char *runner,
                          const char *runtime_dir, const char *tbset)
{
    GError *gerror = NULL;
    gchar *executable = g_file_read_link("/proc/self/exe", &gerror);
    if (!executable) {
        fprintf(stderr, "latc: cannot locate compiler executable: %s\n",
                gerror ? gerror->message : "unknown error");
        g_clear_error(&gerror);
        return 1;
    }
#ifdef LATC_INSTALLED_SCRIPT_DIR
    const char *script_dir = getenv("LATC_SCRIPT_DIR");
    if (!script_dir || !*script_dir) script_dir = LATC_INSTALLED_SCRIPT_DIR;
    gchar *script = g_build_filename(script_dir,
                                     "compile-aot-v2-module.sh", NULL);
#else
    gchar *build_dir = g_path_get_dirname(executable);
    gchar *tool_dir = g_path_get_dirname(build_dir);
    gchar *script = g_build_filename(tool_dir, "scripts",
                                     "compile-aot-v2-module.sh", NULL);
#endif
    pid_t child = fork();
    if (child == 0) {
        execl(script, script, executable, runner, input, runtime_dir, output,
              tbset, (char *)NULL);
        fprintf(stderr, "latc: cannot execute %s: %s\n", script,
                strerror(errno));
        _exit(127);
    }
    g_free(script);
#ifndef LATC_INSTALLED_SCRIPT_DIR
    g_free(tool_dir);
    g_free(build_dir);
#endif
    g_free(executable);
    if (child < 0) {
        fprintf(stderr, "latc: cannot start module compiler: %s\n",
                strerror(errno));
        return 1;
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "latc: cannot wait for module compiler: %s\n",
                    strerror(errno));
            return 1;
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

typedef struct EmitCfg {
    const char *guest, *tbset;
    LatcExecRanges ranges;
    uint8_t digest[32];
    char error[256];
    gint64 apply_us;
} EmitCfg;

static int prepare_emit_cfg(EmitCfg *cfg)
{
    uint8_t applied_digest[32];
    gint64 cfg_start = latc_cfg_timing_start();
    int result = latc_source_load_ranges(cfg->guest, &cfg->ranges,
                                         cfg->error, sizeof(cfg->error));
    gint64 cfg_us = latc_cfg_timing_elapsed(cfg_start);
    if (result) return -1;
    if (cfg->tbset) {
        gint64 apply_start = cfg_start ? g_get_monotonic_time() : 0;
        result = latc_tbset_apply(cfg->tbset, cfg->guest, &cfg->ranges, true,
                                  applied_digest,
                                  cfg->error, sizeof(cfg->error));
        if (result) return -1;
        memcpy(cfg->digest, applied_digest, sizeof(cfg->digest));
        cfg->apply_us = latc_cfg_timing_elapsed(apply_start);
    } else if (file_digest(cfg->guest, cfg->digest, cfg->error,
                           sizeof(cfg->error))) {
        return -1;
    }
    if (cfg_start) {
        char source[65];
        digest_hex(cfg->digest, source);
        latc_cfg_timing_report(source, "emit_aot_v2", "ranges", cfg_us);
    }
    return 0;
}

static int emit_module_command(const char *native, const char *output,
                               EmitCfg *cfg,
                               char *error, size_t error_size)
{
    if (prepare_emit_cfg(cfg)) {
        g_strlcpy(error, cfg->error, error_size);
        return -1;
    }
    gint64 pack_start = latc_cfg_timing_start();
    int result = lat_aot_v2_emit_module_sources_verified(
        native, output, cfg->digest, error, error_size);
    if (pack_start) {
        char source[65];
        digest_hex(cfg->digest, source);
        fprintf(stderr, "latc: compile timing source=%s"
                " emit_tbset_apply_ms=%" G_GINT64_FORMAT
                " emit_module_pack_ms=%" G_GINT64_FORMAT "\n",
                source, cfg->apply_us / 1000,
                latc_cfg_timing_elapsed(pack_start) / 1000);
    }
    latc_exec_ranges_destroy(&cfg->ranges);
    return result;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "build-id") == 0) {
        puts(LATC_BUILD_ID);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "file-digest")) {
        if (argc == 2) {
            char standard_input[] = "-";
            char *paths[] = { standard_input };
            return print_file_digests(1, paths);
        }
        return print_file_digests(argc - 2, argv + 2);
    }
    if (argc < 3) {
        usage(argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "compile-module") == 0) {
        const char *input = argv[2];
        const char *output = NULL;
        const char *runner = getenv("LATC_AOT_RUNNER");
        const char *runtime_dir = getenv("LATC_AOT_RUNTIME_DIR");
        const char *tbset = NULL;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
                output = argv[++i];
            } else if (strcmp(argv[i], "--runner") == 0 && i + 1 < argc) {
                runner = argv[++i];
            } else if (strcmp(argv[i], "--runtime-dir") == 0 &&
                       i + 1 < argc) {
                runtime_dir = argv[++i];
            } else if (strcmp(argv[i], "--tbset") == 0 && i + 1 < argc) {
                tbset = argv[++i];
            } else {
                usage(argv[0]);
                return 2;
            }
        }
        if (!output || !runner || !*runner || !runtime_dir || !*runtime_dir ||
            !tbset) {
            usage(argv[0]);
            return 2;
        }
        return compile_module(input, output, runner, runtime_dir, tbset);
    }
    if (strcmp(argv[1], "inspect-native") == 0) {
        int json = 0;
        const char *path = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) json = 1;
            else if (!path) path = argv[i];
            else { usage(argv[0]); return 2; }
        }
        if (!path) { usage(argv[0]); return 2; }
        return inspect_native(path, json);
    }
    if (strcmp(argv[1], "inspect-module") == 0) {
        int json = 0;
        const char *path = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) {
                json = 1;
            } else if (!path) {
                path = argv[i];
            } else {
                usage(argv[0]);
                return 2;
            }
        }
        if (!path) {
            usage(argv[0]);
            return 2;
        }
        return inspect_module(path, json);
    }
    if (strcmp(argv[1], "validate-module-tbset") == 0) {
        char error[256] = {0};
        if (argc != 4) { usage(argv[0]); return 2; }
        if (lat_aot_v2_module_validate_tbset_file(argv[2], argv[3], error, sizeof(error))) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        return 0;
    }
    if (strcmp(argv[1], "validate-module-replacement") == 0) {
        char error[256] = {0};
        if (argc != 4) {
            usage(argv[0]);
            return 2;
        }
        if (lat_aot_v2_module_validate_replacement_file(
                argv[2], argv[3], error, sizeof(error))) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        return 0;
    }
    if (strcmp(argv[1], "emit-module-tbset") == 0) {
        char error[256] = {0};
        LatAotModuleInfoV2 info;
        LatTbKeySet keys = {0};
        if (argc != 5 || strcmp(argv[3], "-o")) {
            usage(argv[0]);
            return 2;
        }
        if (lat_aot_v2_module_read_tbset_file(
                argv[2], &info, &keys, error, sizeof(error))) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        int fd = open(argv[4], O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        int result = fd < 0 ? -1 : lat_tb_key_set_write_fd_mode(fd, &keys,
            lat_aot_module_tb_flags(info.note.module_flags), error, sizeof(error));
        if (fd < 0) {
            snprintf(error, sizeof(error), "cannot create TB set: %s",
                     strerror(errno));
        }
        if (fd >= 0 && close(fd) && !result) {
            snprintf(error, sizeof(error), "cannot close TB set: %s",
                     strerror(errno));
            result = -1;
        }
        lat_tb_key_set_destroy(&keys);
        if (result) {
            if (fd >= 0) {
                unlink(argv[4]);
            }
            fprintf(stderr, "latc: %s\n", error);
        }
        return result ? 1 : 0;
    }
    if (strcmp(argv[1], "missing-module-tbset") == 0) {
        if (argc != 6 || strcmp(argv[4], "-o")) {
            usage(argv[0]);
            return 2;
        }
        return missing_module_tbset(argv[2], argv[3], argv[5]);
    }
    if (!strcmp(argv[1], "validate-native-base")) {
        if (argc != 4) { usage(argv[0]); return 2; }
        char error[256] = {0};
        LatAotModuleInfoV2 info;
        LatNativeImageHeaderV2 header;
        uint8_t codegen[32];
        lat_aot_v2_codegen_digest(LATC_BUILD_ID, codegen);
        if (lat_aot_v2_module_inspect_file(argv[2], &info, error, sizeof(error)) ||
            lat_native_image_inspect_file(argv[3], &header, error, sizeof(error))) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        if (memcmp(info.note.source_sha256, header.guest_sha256, 32) ||
            memcmp(info.note.codegen_id, codegen, 32) ||
            strcmp(header.lat_build_id, LATC_BUILD_ID)) {
            fprintf(stderr, "latc: native base source or codegen mismatch\n");
            return 1;
        }
        return 0;
    }
    if (strcmp(argv[1], "mark-native-x86") == 0) {
        char error[256] = {0};
        if (argc != 3) { usage(argv[0]); return 2; }
        if (lat_native_image_mark_x86_static_file(argv[2], error,
                                                  sizeof(error))) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        return 0;
    }
    if (strcmp(argv[1], "plan-native-tus") == 0) {
        if (argc != 6 || strcmp(argv[4], "-o")) { usage(argv[0]); return 2; }
        return plan_native_tus(argv[2], argv[3], argv[5], false, false);
    }
    if (strcmp(argv[1], "plan-native-config") == 0) {
        if (argc != 6 || strcmp(argv[4], "-o")) { usage(argv[0]); return 2; }
        return plan_native_tus(argv[2], argv[3], argv[5], true, false);
    }
    if (strcmp(argv[1], "prepare-native-migration") == 0) {
        const char *output = NULL, *compile = NULL, *report = NULL;
        for (int i = 5; i < argc; i++) {
            if (strcmp(argv[i], "-o") == 0 && i + 1 < argc && !output) {
                output = argv[++i];
            } else if (strcmp(argv[i], "--compile-tbset") == 0 &&
                       i + 1 < argc && !compile) {
                compile = argv[++i];
            } else if (strcmp(argv[i], "--report") == 0 &&
                       i + 1 < argc && !report) {
                report = argv[++i];
            } else {
                usage(argv[0]);
                return 2;
            }
        }
        if (argc < 5 || !output || !compile) {
            usage(argv[0]);
            return 2;
        }
        return prepare_native_migration(argv[2], argv[3], argv[4],
                                        output, compile, report);
    }
    if (strcmp(argv[1], "merge-native-migrated") == 0) {
        if (argc != 9 || strcmp(argv[7], "-o")) {
            usage(argv[0]);
            return 2;
        }
        return merge_reuse_native(argv[2], argv[3], argv[4], argv[5],
                                  argv[6], argv[8]);
    }
    if (strcmp(argv[1], "extract-native-tus") == 0) {
        if (argc != 6 || strcmp(argv[4], "-o")) { usage(argv[0]); return 2; }
        return plan_native_tus(argv[2], argv[3], argv[5], false, true);
    }
    if (!strcmp(argv[1], "audit-native-tu-references") ||
        !strcmp(argv[1], "audit-native-tu-execution")) {
        if (argc != 3) { usage(argv[0]); return 2; }
        g_autofree char *data = NULL;
        gsize size;
        GError *gerror = NULL;
        char error[256] = {0};
        LatNativeTuReferenceAudit audit;
        LatNativeTuExecutionAudit execution;
        if (!g_file_get_contents(argv[2], &data, &size, &gerror)) {
            fprintf(stderr, "latc: %s\n", gerror->message);
            g_clear_error(&gerror);
            return 1;
        }
        if (!strcmp(argv[1], "audit-native-tu-execution")) {
            if (lat_native_tu_audit_execution(data, size, &execution, error, sizeof(error))) {
                fprintf(stderr, "latc: %s\n", error);
                return 1;
            }
            printf("entries=%" PRIu64 "\nreachable_words=%" PRIu64
                   "\nrecorded_transfers=%" PRIu64 "\nlocal_transfers=%" PRIu64
                   "\nhelper_calls=%" PRIu64 "\ndispatch_windows=%" PRIu64
                   "\nmovement_certified=false\n", execution.entries,
                   execution.reachable_words, execution.recorded_transfers,
                   execution.local_transfers, execution.helper_calls,
                   execution.dispatch_windows);
            return 0;
        }
        if (lat_native_tu_audit_references(data, size, &audit, error, sizeof(error))) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        printf("instructions=%" PRIu64 "\npatch_windows=%" PRIu64
               "\nlocal_branches=%" PRIu64 "\nlocal_addresses=%" PRIu64
               "\nmovement_certified=false\n", audit.instructions,
               audit.patch_windows, audit.local_branches, audit.local_addresses);
        return 0;
    }
    if (strcmp(argv[1], "merge-native") == 0) {
        const char *output = NULL;
        char error[256] = {0};
        if (argc == 6 && !strcmp(argv[4], "-o")) output = argv[5];
        if (!output) { usage(argv[0]); return 2; }
        if (lat_native_image_merge_files(argv[2], argv[3], output,
                                         error, sizeof(error))) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        return 0;
    }
    if (strcmp(argv[1], "split-tbset") == 0) {
        if (argc != 5 && argc != 6) {
            usage(argv[0]);
            return 2;
        }
        return split_tbset(argv[2], argv[3], argv[4], argc == 6 ? argv[5] : NULL);
    }
    if (strcmp(argv[1], "emit-aot-v2") == 0) {
        char error[256] = {0};
        if (argc < 4 || argc > 6) {
            usage(argv[0]);
            return 2;
        }
        const char *guest = argc > 4 ? argv[4] : NULL;
        const char *tbset = argc > 5 ? argv[5] : NULL;
        int result;
        if (!guest) {
            result = lat_aot_v2_emit_module_sources(
                argv[2], argv[3], error, sizeof(error));
        } else {
            EmitCfg cfg = { .guest = guest, .tbset = tbset };
            result = emit_module_command(argv[2], argv[3], &cfg,
                                         error, sizeof(error));
        }
        if (result) {
            fprintf(stderr, "latc: %s\n", error);
            return 1;
        }
        printf("output_directory=%s\n", argv[3]);
        return 0;
    }
    usage(argv[0]);
    return 2;
}
