#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "lat-file-digest.h"
#include "journal-store.h"
#include "lat-aot-v2.h"
#include "latcd-protocol.h"
#include "lat-translation-config.h"

#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef struct Registration {
    uint8_t magic[8];
    uint64_t capacity;
    LatKeyJournalIdentity identity;
} Registration;

_Static_assert(sizeof(Registration) == 160, "registration layout");

typedef struct PackedRegistration {
    Registration record;
    uint32_t config_size;
    uint8_t data[LATCD_JOURNAL_CONFIG_LIMIT + PATH_MAX - 1];
} PackedRegistration;

typedef struct StreamMetadata {
    Registration record;
    size_t config_size;
    size_t stored_size;
    uint8_t config[LATCD_JOURNAL_CONFIG_LIMIT];
    char path[PATH_MAX];
} StreamMetadata;

#define PACKED_REGISTRATION_HEADER offsetof(PackedRegistration, data)
_Static_assert(PACKED_REGISTRATION_HEADER == 164, "packed registration layout");

typedef struct JournalInventory {
    unsigned slots;
    unsigned bitmaps;
    uint64_t bytes;
} JournalInventory;

static int fail(char *error, size_t size, const char *format, ...)
{
    if (error && size) {
        va_list args;
        va_start(args, format);
        vsnprintf(error, size, format, args);
        va_end(args);
    }
    return -1;
}

static void hex(const uint8_t *bytes, size_t size, char *text)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < size; i++) {
        text[2 * i] = digits[bytes[i] >> 4];
        text[2 * i + 1] = digits[bytes[i] & 15];
    }
    text[2 * size] = 0;
}

static bool stream_name(const char *name)
{
    if (strlen(name) != 32) return false;
    for (size_t i = 0; i < 32; i++)
        if (!(name[i] >= '0' && name[i] <= '9') &&
            !(name[i] >= 'a' && name[i] <= 'f')) return false;
    return true;
}

static int directory_at(int parent, const char *name, bool create)
{
    if (create && mkdirat(parent, name, 0700) && errno != EEXIST) return -1;
    int fd = openat(parent, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    if (fd < 0) return -1;
    int result = fstat(fd, &st);
    if (!result && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700) return fd;
    int saved = result ? errno : EPERM;
    close(fd);
    errno = saved;
    return -1;
}

static int root_open(const char *cache, bool create)
{
    int parent = open(cache, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (parent < 0) return -1;
    int fd = directory_at(parent, ".journals", false);
    if (fd < 0 && create && errno == ENOENT) {
        fd = directory_at(parent, ".journals", true);
        if (fd >= 0 && fsync(parent)) {
            close(fd);
            fd = -1;
        }
    }
    int saved = errno;
    close(parent);
    errno = saved;
    return fd;
}

static bool lock_store(int fd, int mode)
{
    int result;
    do { result = flock(fd, mode); } while (result && errno == EINTR);
    return result == 0;
}

int latcd_journal_prepare_root(const char *cache)
{
    int root = root_open(cache, true);
    return root < 0 ? -1 : close(root);
}

static bool read_exact(int fd, void *bytes, size_t size)
{
    size_t done = 0;
    while (done < size) {
        ssize_t count = pread(fd, (char *)bytes + done, size - done, done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        done += count;
    }
    return true;
}

static int stage_file(int directory, const char *name, const void *bytes, size_t size)
{
    int fd = openat(directory, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                    O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < size) {
        ssize_t count = write(fd, (const char *)bytes + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        done += count;
    }
    if (done != size || fchmod(fd, 0400)) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool write_file(int directory, const char *name, const void *bytes, size_t size)
{
    int fd = stage_file(directory, name, bytes, size);
    if (fd < 0) return false;
    bool ok = !fsync(fd);
    if (close(fd)) ok = false;
    return ok;
}

static int readonly_file(int directory, const char *name, uint64_t limit,
                          bool single_link, struct stat *st)
{
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0 && !fstat(fd, st) && S_ISREG(st->st_mode) &&
        st->st_uid == geteuid() && (st->st_mode & 0777) == 0400 &&
        (!single_link || st->st_nlink == 1) && st->st_size > 0 &&
        (uint64_t)st->st_size <= limit) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

int latcd_journal_open_deferred_config(const char *cache, bool collect)
{
    int dir = directory_at(AT_FDCWD, cache, false);
    if (dir < 0) return -1;
    struct stat st;
    errno = 0;
    int fd = readonly_file(dir, LATCD_DEFERRED_CONFIG, LATCD_JOURNAL_CONFIG_LIMIT,
                           true, &st);
    int saved = errno;
    close(dir);
    if (fd < 0) {
        errno = saved ? saved : EINVAL;
    } else if (!lock_store(fd, collect ? LOCK_EX | LOCK_NB : LOCK_SH)) {
        saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int latcd_journal_bind_deferred_config(const char *cache, const void *bytes,
                                     size_t size)
{
    int dir = directory_at(AT_FDCWD, cache, false);
    if (dir < 0) return -1;
    int result = -1;
    struct stat st;
    int found = fstatat(dir, LATCD_DEFERRED_CONFIG, &st, AT_SYMLINK_NOFOLLOW);
    if (!found) {
        result = 0;
    } else if (errno == ENOENT) {
        /* Never rebind an existing journal or published cache to new options. */
        g_autoptr(GDir) contents = g_dir_open(cache, 0, NULL);
        const char *name;
        if (!contents) goto out;
        while ((name = g_dir_read_name(contents))) {
            if (!strcmp(name, ".journals") || g_str_has_suffix(name, ".current")) {
                result = fstatat(dir, LATCD_DEFERRED_CONFIG, &st, AT_SYMLINK_NOFOLLOW);
                goto out;
            }
        }
        g_autofree char *tmp = g_build_filename(cache, ".deferred-config-XXXXXX", NULL);
        int fd = g_mkstemp_full(tmp, O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) goto out;
        bool ok = write(fd, bytes, size) == (ssize_t)size &&
                  !fchmod(fd, 0400) && !fsync(fd);
        if (close(fd)) ok = false;
        if (ok && (!syscall(SYS_renameat2, AT_FDCWD, tmp, dir,
                            LATCD_DEFERRED_CONFIG, RENAME_NOREPLACE) ||
                   errno == EEXIST)) {
            result = fsync(dir);
        }
        unlink(tmp);
    }
out:
    close(dir);
    return result;
}

static bool hash_fd(int fd, uint8_t digest[32])
{
    LatFileDigest *hash = lat_file_digest_new();
    uint8_t buffer[65536];
    off_t offset = 0;
    struct stat before, after;
    bool ok = !fstat(fd, &before);
    while (ok && offset < before.st_size) {
        ssize_t count = pread(fd, buffer, MIN(sizeof(buffer), (size_t)(before.st_size - offset)), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { ok = false; break; }
        lat_file_digest_update(hash, buffer, count);
        offset += count;
    }
    ok = ok && !fstat(fd, &after) && before.st_size == after.st_size &&
        before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
        before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
        before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
        before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    gsize size = 32;
    if (ok) lat_file_digest_get(hash, digest, &size);
    lat_file_digest_free(hash);
    return ok;
}

static bool copy_bound_source(int source, const struct stat *before, int directory,
                              const uint8_t expected[32])
{
    int output = openat(directory, "source", O_WRONLY | O_CLOEXEC | O_CREAT |
                        O_EXCL | O_NOFOLLOW, 0600);
    if (output < 0) return false;
    LatFileDigest *hash = lat_file_digest_new();
    uint8_t buffer[65536], digest[32];
    off_t offset = 0;
    bool ok = true;
    while (ok && offset < before->st_size) {
        ssize_t count = pread(source, buffer, MIN((off_t)sizeof(buffer),
                              before->st_size - offset), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { ok = false; break; }
        for (ssize_t done = 0; done < count; ) {
            ssize_t written = write(output, buffer + done, count - done);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { ok = false; break; }
            done += written;
        }
        lat_file_digest_update(hash, buffer, count);
        offset += count;
    }
    gsize size = sizeof(digest);
    lat_file_digest_get(hash, digest, &size);
    lat_file_digest_free(hash);
    struct stat after;
    ok = ok && !memcmp(digest, expected, size) && !fstat(source, &after) &&
        before->st_size == after.st_size && before->st_mtim.tv_sec == after.st_mtim.tv_sec &&
        before->st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
        before->st_ctim.tv_sec == after.st_ctim.tv_sec &&
        before->st_ctim.tv_nsec == after.st_ctim.tv_nsec &&
        !fchmod(output, 0400) && !fsync(output);
    if (close(output)) ok = false;
    return ok;
}

static bool packed_registration(const Registration *record)
{
    return !memcmp(record->magic, "LATJREG5", 8);
}

static bool path_registration(const Registration *record)
{
    return !memcmp(record->magic, "LATJREG4", 8) || packed_registration(record);
}

static bool bitmap_registration(const Registration *record)
{
    return !memcmp(record->magic, "LATJREG2", 8) || path_registration(record);
}

static bool valid_source_path(const char *path, size_t size)
{
    return size && size < PATH_MAX && path[0] == '/' && !memchr(path, 0, size);
}

static bool read_stream_record(int directory, StreamMetadata *meta)
{
    PackedRegistration packed;
    struct stat st;
    int fd = readonly_file(directory, "registration",
        PACKED_REGISTRATION_HEADER + sizeof(packed.data), true, &st);
    if (fd < 0) return false;
    size_t size = st.st_size;
    bool ok = size >= sizeof(packed.record) && read_exact(fd, &packed, size);
    close(fd);
    if (!ok) return false;
    meta->record = packed.record;
    meta->stored_size = size;
    meta->path[0] = 0;
    size_t path_size;
    if (packed_registration(&meta->record)) {
        if (size <= PACKED_REGISTRATION_HEADER ||
            !packed.config_size || packed.config_size > sizeof(meta->config) ||
            packed.config_size >= size - PACKED_REGISTRATION_HEADER) {
            return false;
        }
        path_size = size - PACKED_REGISTRATION_HEADER - packed.config_size;
        const char *path = (const char *)packed.data + packed.config_size;
        if (!valid_source_path(path, path_size)) return false;
        memcpy(meta->path, path, path_size);
        memcpy(meta->config, packed.data, packed.config_size);
        meta->config_size = packed.config_size;
    } else {
        if (size != sizeof(meta->record)) return false;
        if (!path_registration(&meta->record)) return true;
        fd = readonly_file(directory, LATCD_JOURNAL_SOURCE_PATH,
                           sizeof(meta->path) - 1, true, &st);
        if (fd < 0) return false;
        path_size = st.st_size;
        ok = read_exact(fd, meta->path, path_size) &&
             valid_source_path(meta->path, path_size);
        close(fd);
        if (!ok) return false;
        meta->stored_size += path_size;
    }
    meta->path[path_size] = 0;
    return true;
}

static int open_path_source(const char *path, int *source)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return errno == ENOENT || errno == ENOTDIR || errno == ELOOP ||
               errno == EACCES || errno == EPERM ? 1 : -1;
    }
    int result = fstat(fd, &st) ? -1 :
        (!S_ISREG(st.st_mode) || st.st_size <= 0 ||
         (uint64_t)st.st_size > LATCD_JOURNAL_MAX_SOURCE_BYTES ? 1 : 0);
    if (result) close(fd);
    else *source = fd;
    return result;
}

int latcd_journal_open_receipt_source(int directory, int *source, bool *path_backed)
{
    StreamMetadata meta;
    struct stat st;
    if (!read_stream_record(directory, &meta)) return -1;
    *path_backed = path_registration(&meta.record);
    if (*path_backed) return open_path_source(meta.path, source);
    *source = readonly_file(directory, "source", UINT64_MAX, false, &st);
    return *source < 0 ? -1 : 0;
}

static uint32_t registration_flags(void)
{
    return LAT_AOT_TB_PARALLEL | LAT_AOT_TB_CODE64;
}

static uint64_t receipt_record_limit(const Registration *record)
{
    return MIN(record->capacity, LAT_AOT_V2_TBSET_RECORD_LIMIT);
}

static uint64_t stream_storage(const Registration *record)
{
    /* Reserve final receipt plus one atomic replacement at maximum size. */
    uint64_t data = bitmap_registration(record) ? lat_key_bitmap_size(record->capacity) :
                                                192 + record->capacity * 32;
    return data + 2 * (64 + receipt_record_limit(record) * sizeof(LatTbKey));
}

static bool executable_keys(int fd, const LatTbKeySet *keys)
{
    struct stat st;
    Elf64_Ehdr header;
    if (fstat(fd, &st) || !read_exact(fd, &header, sizeof(header)) ||
        memcmp(header.e_ident, ELFMAG, SELFMAG) ||
        header.e_ident[EI_CLASS] != ELFCLASS64 || header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_machine != EM_X86_64 || (header.e_type != ET_EXEC && header.e_type != ET_DYN) ||
        header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum || header.e_phnum > 4096 ||
        header.e_phoff > (uint64_t)st.st_size ||
        header.e_phnum > ((uint64_t)st.st_size - header.e_phoff) / sizeof(Elf64_Phdr)) return false;
    Elf64_Phdr *programs = g_new(Elf64_Phdr, header.e_phnum);
    size_t size = header.e_phnum * sizeof(*programs);
    bool ok = pread(fd, programs, size, header.e_phoff) == (ssize_t)size;
    uint64_t base = UINT64_MAX;
    for (unsigned i = 0; ok && i < header.e_phnum; i++) {
        Elf64_Phdr *p = &programs[i];
        if (p->p_offset > (uint64_t)st.st_size || p->p_filesz > (uint64_t)st.st_size - p->p_offset ||
            (p->p_type == PT_LOAD && (p->p_filesz > p->p_memsz || p->p_vaddr > UINT64_MAX - p->p_memsz))) {
            ok = false;
            break;
        }
        if (p->p_type == PT_LOAD && p->p_memsz && p->p_vaddr < base) base = p->p_vaddr;
    }
    ok = ok && base != UINT64_MAX;
    for (size_t k = 0; ok && k < keys->count; k++) {
        bool found = false;
        for (unsigned i = 0; i < header.e_phnum; i++) {
            Elf64_Phdr *p = &programs[i];
            if (p->p_type == PT_LOAD && (p->p_flags & PF_X) && p->p_vaddr >= base &&
                keys->keys[k].guest_rva >= p->p_vaddr - base &&
                keys->keys[k].guest_rva - (p->p_vaddr - base) < p->p_memsz) found = true;
        }
        ok = found;
    }
    g_free(programs);
    return ok;
}

static int receipt_read(int directory, const Registration *record, int source,
                         LatTbKeySet *set, char *error, size_t error_size)
{
    memset(set, 0, sizeof(*set));
    memcpy(set->source_sha256, record->identity.source_sha256, 32);
    struct stat st;
    if (fstatat(directory, "received.tbset", &st, AT_SYMLINK_NOFOLLOW))
        return errno == ENOENT ? 0 : -1;
    int fd = readonly_file(directory, "received.tbset",
        64 + receipt_record_limit(record) * sizeof(LatTbKey), true, &st);
    if (fd < 0) return fail(error, error_size, "invalid journal receipt file");
    int result = lat_tb_key_set_read_fd_mode(fd, record->identity.source_sha256,
        registration_flags(), set, error, error_size);
    close(fd);
    if (!result && (set->sequence ||
        (source >= 0 && !executable_keys(source, set)))) {
        lat_tb_key_set_destroy(set);
        result = fail(error, error_size, "invalid journal receipt range/sequence");
    }
    return result;
}

static int bitmap_add_key(const LatTbKey *key, void *opaque)
{
    GArray *keys = opaque;
    if (keys->len == LAT_AOT_V2_TBSET_RECORD_LIMIT) {
        errno = E2BIG;
        return -1;
    }
    g_array_append_val(keys, *key);
    return 0;
}

static int receipt_collect(int directory, const Registration *record, int source,
                            const LatKeyJournal *journal, int bitmap_fd, uint64_t *received,
                            char *error, size_t error_size)
{
    LatTbKeySet old = {0}, current = {0};
    if (receipt_read(directory, record, source, &old, error, error_size)) return -1;
    memcpy(current.source_sha256, record->identity.source_sha256, 32);
    int result = -1;
    if (bitmap_fd >= 0) {
        GArray *keys = g_array_new(false, false, sizeof(LatTbKey));
        int collected = lat_key_bitmap_collect(bitmap_fd, record->capacity,
            &record->identity, bitmap_add_key, keys, error, error_size);
        current.count = keys->len;
        current.keys = (LatTbKey *)g_array_free(keys, false);
        if (collected) goto out;
    } else {
        current.keys = g_new(LatTbKey, journal->capacity);
        for (uint64_t i = 0; i < journal->capacity; ) {
            size_t count = MIN(journal->capacity - i, LAT_KEY_JOURNAL_READ_BATCH);
            size_t ready;
            if (lat_key_journal_read_batch(journal, i, count,
                    &current.keys[current.count], &ready, error, error_size)) goto out;
            current.count += ready;
            i += count;
        }
    }
    if ((bitmap_fd < 0 && lat_tb_key_set_sort_unique(&current, error, error_size)) ||
        !executable_keys(source, &current)) {
        fail(error, error_size, "journal keys outside executable source ranges");
        goto out;
    }
    for (size_t i = 0; i < old.count; i++) {
        if (!lat_tb_key_set_contains(&current, old.keys[i].guest_rva, old.keys[i].flags)) {
            fail(error, error_size, "journal lost previously received key");
            goto out;
        }
    }
    if (old.count != current.count) {
        /* Leftover replacement from a killed writer is unacknowledged; original
         * journal and receipt remain authoritative. Never follow an old link.
         */
        struct stat st;
        if (!fstatat(directory, "received.next", &st, AT_SYMLINK_NOFOLLOW)) {
            if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
                unlinkat(directory, "received.next", 0)) goto out;
        } else if (errno != ENOENT) goto out;
        int output = openat(directory, "received.next", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (output < 0) goto out;
        bool ok = !lat_tb_key_set_write_fd_mode(output, &current,
                      registration_flags(), error, error_size) &&
            !fchmod(output, 0400) && !fsync(output);
        if (close(output)) ok = false;
        if (ok) ok = !renameat(directory, "received.next", directory, "received.tbset") && !fsync(directory);
        if (!ok) goto out;
    }
    *received += current.count;
    result = 0;
out:
    lat_tb_key_set_destroy(&old);
    lat_tb_key_set_destroy(&current);
    return result;
}

static int read_stream_config(int directory, const char *name,
    const uint8_t build[32], const uint8_t codegen[32], StreamMetadata *meta,
    char *error, size_t error_size)
{
    const Registration *record = &meta->record;
    if (!read_stream_record(directory, meta)) {
        return fail(error, error_size, "invalid journal registration");
    }
    char epoch[33];
    hex(record->identity.epoch, 16, epoch);
    bool bitmap = bitmap_registration(record);
    if ((!bitmap && memcmp(record->magic, "LATJREG1", 8)) || strcmp(epoch, name) ||
        memcmp(record->identity.build_sha256, build, 32) ||
        memcmp(record->identity.codegen_sha256, codegen, 32) ||
        !record->capacity || record->capacity > (bitmap ? LAT_KEY_BITMAP_MAX_SPAN :
                                                        LAT_KEY_JOURNAL_MAX_SLOTS)) {
        return fail(error, error_size, "invalid journal registration");
    }
    if (!packed_registration(record)) {
        struct stat st;
        int fd = readonly_file(directory, "config", sizeof(meta->config), true, &st);
        bool ok = fd >= 0 && read_exact(fd, meta->config, st.st_size);
        if (fd >= 0) close(fd);
        if (!ok) return fail(error, error_size, "cannot read journal configuration");
        meta->config_size = st.st_size;
        meta->stored_size += st.st_size;
    }
    LatTranslationConfig decoded;
    uint8_t digest[32];
    if (lat_translation_config_decode(meta->config, meta->config_size, build, &decoded,
                                       error, error_size) ||
        lat_translation_config_digest(&decoded, digest, error, error_size)) return -1;
    if (memcmp(digest, record->identity.config_sha256, sizeof(digest))) {
        return fail(error, error_size, "journal configuration identity mismatch");
    }
    return 0;
}

int latcd_journal_read_config(int directory, const char *stream,
    const uint8_t build[32], const uint8_t codegen[32],
    uint8_t config[LATCD_JOURNAL_CONFIG_LIMIT], size_t *config_size,
    uint8_t source_sha[32], char *error, size_t error_size)
{
    StreamMetadata meta;
    int result = read_stream_config(directory, stream, build, codegen, &meta, error, error_size);
    if (!result) {
        memcpy(source_sha, meta.record.identity.source_sha256, 32);
        memcpy(config, meta.config, meta.config_size);
        *config_size = meta.config_size;
    }
    return result;
}

int latcd_journal_map_bitmap(int directory, const char *stream,
    const uint8_t build[32], const uint8_t codegen[32], const uint8_t config_digest[32],
    LatKeyBitmap *bitmap, uint8_t source_sha[32], bool *packed,
    char *error, size_t error_size)
{
    StreamMetadata meta;
    if (read_stream_config(directory, stream, build, codegen, &meta, error, error_size)) {
        return -1;
    }
    const Registration record = meta.record;
    if (!bitmap_registration(&record) ||
        memcmp(record.identity.config_sha256, config_digest, 32)) {
        return fail(error, error_size, "incompatible recorded bitmap");
    }
    int fd = lat_key_bitmap_open_at(directory, "keys", record.capacity,
                                    &record.identity, true, error, error_size);
    if (fd < 0) {
        return -1;
    }
    int result = lat_key_bitmap_map(fd, record.capacity, &record.identity, bitmap,
                                   error, error_size);
    close(fd);
    if (!result && bitmap->flags != registration_flags()) {
        lat_key_bitmap_close(bitmap);
        return fail(error, error_size, "wrong recorded bitmap mode");
    }
    if (!result) {
        memcpy(source_sha, record.identity.source_sha256, 32);
        *packed = packed_registration(&record);
    }
    return result;
}

static int recover_stream(int root, const char *name, const uint8_t build[32],
                           const uint8_t codegen[32], uint64_t max_bytes,
                           JournalInventory *inventory, bool metadata_only,
                           uint64_t *received, GHashTable *unavailable,
                           char *error, size_t error_size)
{
    if (error && error_size) error[0] = 0;
    int directory = directory_at(root, name, false);
    StreamMetadata meta = {0};
    uint8_t digest[32];
    bool ok = directory >= 0 && !read_stream_config(directory, name, build,
        codegen, &meta, error, error_size);
    const Registration record = meta.record;
    bool bitmap = ok && bitmap_registration(&record);
    if (ok) {
        ok = bitmap ? inventory->bitmaps < LATCD_JOURNAL_MAX_BITMAPS :
                      inventory->slots < LATCD_JOURNAL_MAX_STREAMS;
    }
    uint64_t size = ok ? meta.stored_size + stream_storage(&record) : 0;
    struct stat st;
    bool path = ok && path_registration(&record);
    int fd = -1;
    if (ok && !path) {
        fd = readonly_file(directory, "source", max_bytes, false, &st);
        ok = fd >= 0;
        if (ok) size += st.st_size;
        if (ok && !metadata_only) {
            ok = hash_fd(fd, digest) && !memcmp(digest, record.identity.source_sha256, 32);
        }
    }
    ok = ok && size <= max_bytes && inventory->bytes <= max_bytes - size;
    LatKeyJournal journal = { .fd = -1 };
    int bitmap_fd = -1;
    if (ok && bitmap) {
        bitmap_fd = lat_key_bitmap_open_at(directory, "keys", record.capacity,
                                           &record.identity, false, error, error_size);
        ok = bitmap_fd >= 0;
    } else if (ok) {
        ok = !lat_key_journal_open_at(directory, "keys", &record.identity,
                                      false, &journal, error, error_size) &&
             journal.capacity == record.capacity;
    }
    bool skip = false;
    if (ok && path && received) {
        int result = open_path_source(meta.path, &fd);
        ok = result >= 0 && (result > 0 || hash_fd(fd, digest));
        skip = ok && (result > 0 || memcmp(digest, record.identity.source_sha256, 32));
        if (skip) {
            if (unavailable) g_hash_table_add(unavailable, g_strdup(name));
            fprintf(stderr, "latcd: skipping journal %s: original image unavailable or changed\n",
                    name);
        }
    }
    if (ok && received && !skip) {
        ok = !receipt_collect(directory, &record, fd, &journal, bitmap_fd,
                              received, error, error_size);
    } else if (ok && !metadata_only && !skip) {
        LatTbKeySet previous;
        ok = !receipt_read(directory, &record, fd, &previous, error, error_size);
        if (ok) lat_tb_key_set_destroy(&previous);
    }
    if (bitmap_fd >= 0) close(bitmap_fd);
    lat_key_journal_close(&journal);
    if (fd >= 0) close(fd);
    if (directory >= 0) close(directory);
    if (!ok) {
        if (error && error_size && *error) return -1;
        return fail(error, error_size, "invalid or over-quota journal stream %s", name);
    }
    inventory->bytes += size;
    if (bitmap) inventory->bitmaps++;
    else inventory->slots++;
    return 0;
}

static int scan(int root, const uint8_t build[32], const uint8_t codegen[32],
                 uint64_t max_bytes, JournalInventory *inventory, bool metadata_only,
                 uint64_t *received, GHashTable *unavailable,
                 char *error, size_t error_size)
{
    int copy = openat(root, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    DIR *directory = copy >= 0 ? fdopendir(copy) : NULL;
    if (!directory) { if (copy >= 0) close(copy); return -1; }
    *inventory = (JournalInventory){0};
    int result = 0;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(directory))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (!strcmp(entry->d_name, ".staging")) {
            int staging = directory_at(root, entry->d_name, false);
            if (staging < 0) { result = -1; break; }
            close(staging);
            errno = 0;
            continue;
        }
        if (!stream_name(entry->d_name) ||
            recover_stream(root, entry->d_name, build, codegen, max_bytes,
                            inventory, metadata_only, received, unavailable, error, error_size)) {
            result = -1;
            break;
        }
        errno = 0;
    }
    if (!entry && errno) result = -1;
    closedir(directory);
    return result;
}

int latcd_journal_recover(const char *cache, const uint8_t build[32],
    const uint8_t codegen[32], uint64_t max_bytes, unsigned *count,
    char *error, size_t error_size)
{
    *count = 0;
    int root = root_open(cache, false);
    if (root < 0) {
        if (errno == ENOENT) return 0;
        return fail(error, error_size, "cannot open journal store");
    }
    JournalInventory inventory = {0};
    int result = lock_store(root, LOCK_SH) ?
        scan(root, build, codegen, max_bytes, &inventory, false, NULL, NULL, error, error_size) :
        fail(error, error_size, "cannot lock journal store for recovery");
    *count = inventory.slots + inventory.bitmaps;
    close(root);
    return result;
}

int latcd_journal_collect(const char *cache, const uint8_t build[32],
    const uint8_t codegen[32], uint64_t max_bytes, unsigned *count,
    uint64_t *received_keys, GHashTable *unavailable, char *error, size_t error_size)
{
    *count = 0;
    *received_keys = 0;
    int root = root_open(cache, false);
    if (root < 0) return errno == ENOENT ? 0 : fail(error, error_size, "cannot open journal store");
    JournalInventory inventory = {0};
    int result = lock_store(root, LOCK_EX) ?
        scan(root, build, codegen, max_bytes, &inventory, false, received_keys,
             unavailable, error, error_size) :
        fail(error, error_size, "cannot lock journal store for collection");
    *count = inventory.slots + inventory.bitmaps;
    close(root);
    return result;
}

static int hex_digit(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    return -1;
}

static bool journal_id_matches_name(uint64_t journal_id, const char *name)
{
    uint64_t value = 0;

    if (!stream_name(name)) return false;
    for (unsigned i = 0; i < 8; i++) {
        int high = hex_digit(name[2 * i]);
        int low = hex_digit(name[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        value |= (uint64_t)((high << 4) | low) << (8 * i);
    }
    return value == journal_id;
}

int latcd_journal_append(const char *cache, uint64_t journal_id,
    int source_fd, int config_fd, const uint8_t build[32],
    const uint8_t codegen[32], const LatTbKey *key, uint8_t source_sha[32],
    uint64_t *slot, char *error, size_t error_size)
{
    if (!cache || source_fd < 0 || config_fd < 0 || !build || !codegen ||
        !key || !source_sha || key->flags != 3 || key->reserved) {
        return fail(error, error_size, "invalid journal append arguments");
    }
    if (slot) *slot = 0;
    int root = root_open(cache, false);
    if (root < 0) return fail(error, error_size, "cannot open journal store");
    int copy = openat(root, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    DIR *directory_list = copy >= 0 ? fdopendir(copy) : NULL;
    if (!directory_list) {
        if (copy >= 0) close(copy);
        close(root);
        return fail(error, error_size, "cannot scan journal store");
    }
    bool found = false;
    int result = -1;
    char stream[33] = {0};
    Registration selected = {0};
    struct dirent *entry;
    while ((entry = readdir(directory_list))) {
        if (!journal_id_matches_name(journal_id, entry->d_name)) continue;
        if (found) {
            fail(error, error_size, "ambiguous journal epoch");
            goto out;
        }
        int directory = directory_at(root, entry->d_name, false);
        struct stat st;
        int registration = directory >= 0 ?
            readonly_file(directory, "registration", sizeof(Registration), true,
                          &st) : -1;
        bool valid = registration >= 0 && st.st_size == sizeof(selected) &&
            read_exact(registration, &selected, sizeof(selected));
        if (registration >= 0) close(registration);
        if (directory >= 0) close(directory);
        valid = valid && !memcmp(selected.magic, "LATJREG1", 8) &&
            !memcmp(selected.identity.epoch, &journal_id, sizeof(journal_id)) &&
            !memcmp(selected.identity.build_sha256, build, 32) &&
            !memcmp(selected.identity.codegen_sha256, codegen, 32);
        if (!valid) {
            fail(error, error_size, "invalid journal registration for epoch");
            goto out;
        }
        memcpy(stream, entry->d_name, 33);
        found = true;
    }
    if (!found) {
        fail(error, error_size, "journal epoch not found");
        goto out;
    }
    uint8_t digest[32];
    if (!hash_fd(source_fd, digest) ||
        memcmp(digest, selected.identity.source_sha256, 32)) {
        fail(error, error_size, "journal source identity mismatch");
        goto out;
    }
    memcpy(source_sha, digest, 32);
    uint8_t config[LATCD_JOURNAL_CONFIG_LIMIT];
    struct stat config_stat;
    int seals = fcntl(config_fd, F_GET_SEALS);
    if (seals < 0 ||
        (seals & (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK)) !=
        (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK) ||
        fstat(config_fd, &config_stat) || config_stat.st_size <= 0 ||
        (uint64_t)config_stat.st_size > sizeof(config) ||
        !read_exact(config_fd, config, config_stat.st_size)) {
        fail(error, error_size, "journal configuration is invalid or unsealed");
        goto out;
    }
    LatTranslationConfig decoded;
    if (lat_translation_config_decode(config, config_stat.st_size, build,
                                      &decoded, error, error_size) ||
        lat_translation_config_digest(&decoded, digest, error, error_size)) {
        goto out;
    }
    if (memcmp(digest, selected.identity.config_sha256, 32)) {
        fail(error, error_size, "journal configuration identity mismatch");
        goto out;
    }
    int directory = directory_at(root, stream, false);
    LatKeyJournal journal;
    if (directory < 0) {
        fail(error, error_size, "cannot open journal epoch directory");
        goto out;
    }
    struct stat source_stat;
    int snapshot = readonly_file(directory, "source", UINT64_MAX, false,
                                 &source_stat);
    LatTbKey key_copy = *key;
    LatTbKeySet entry_set = { .count = 1, .keys = &key_copy };
    bool executable = snapshot >= 0 && executable_keys(snapshot, &entry_set);
    if (snapshot >= 0) close(snapshot);
    if (!executable) {
        fail(error, error_size, "journal key is outside executable source ranges");
        close(directory);
        goto out;
    }
    if (lat_key_journal_open_at(directory, "keys", &selected.identity, true,
                                &journal, error, error_size)) {
        close(directory);
        goto out;
    }
    result = lat_key_journal_append(&journal, key, slot, error, error_size);
    lat_key_journal_close(&journal);
    close(directory);
out:
    closedir(directory_list);
    close(root);
    return result;
}

static void set_bitmap_epoch(Registration *record)
{
    GChecksum *hash = g_checksum_new(G_CHECKSUM_SHA256);
    uint8_t digest[32];
    gsize size = sizeof(digest);
    g_checksum_update(hash, record->magic, sizeof(record->magic));
    g_checksum_update(hash, record->identity.source_sha256, 32);
    g_checksum_update(hash, record->identity.build_sha256, 32);
    g_checksum_update(hash, record->identity.codegen_sha256, 32);
    g_checksum_update(hash, record->identity.config_sha256, 32);
    g_checksum_get_digest(hash, digest, &size);
    g_checksum_free(hash);
    memcpy(record->identity.epoch, digest, sizeof(record->identity.epoch));
}

static int reuse_bitmap(int directory, const char *name, const Registration *expected,
                         uint64_t source_size, uint64_t max_bytes,
                         char *error, size_t error_size)
{
    StreamMetadata meta;
    if (read_stream_config(directory, name, expected->identity.build_sha256,
            expected->identity.codegen_sha256, &meta,
            error, error_size)) return -1;
    const Registration record = meta.record;
    if (memcmp(&record, expected, sizeof(record))) {
        return fail(error, error_size, "bitmap registration identity/span mismatch");
    }
    uint64_t overhead = meta.stored_size + stream_storage(&record);
    if (!path_registration(&record)) {
        struct stat st;
        int source = readonly_file(directory, "source", source_size, false, &st);
        if (source < 0) {
            return fail(error, error_size, "invalid shared bitmap source");
        }
        close(source);
        if ((uint64_t)st.st_size != source_size || source_size > max_bytes ||
            overhead > max_bytes - source_size) {
            return fail(error, error_size, "invalid or over-quota shared bitmap source");
        }
        overhead += source_size;
    }
    if (overhead > max_bytes) {
        return fail(error, error_size, "invalid or over-quota shared bitmap source");
    }
    return lat_key_bitmap_open_at(directory, "keys", record.capacity,
                                  &record.identity, true, error, error_size);
}

static gpointer sync_registration_file(gpointer data)
{
    return GINT_TO_POINTER(fsync(GPOINTER_TO_INT(data)));
}

static bool sync_staged_files(int bitmap, int registration)
{
    /* Both files are private until their syncs and the directory sync finish. */
    GThread *worker = g_thread_try_new("latc-journal-sync", sync_registration_file,
                                      GINT_TO_POINTER(registration), NULL);
    bool ok = !fsync(bitmap);
    int status = worker ? GPOINTER_TO_INT(g_thread_join(worker)) : fsync(registration);
    return ok && !status;
}

static int stage_packed_registration(int directory, const Registration *record,
    const uint8_t *config, size_t config_size, const char *path, size_t path_size)
{
    PackedRegistration packed;
    packed.record = *record;
    packed.config_size = config_size;
    memcpy(packed.data, config, config_size);
    memcpy(packed.data + config_size, path, path_size);
    return stage_file(directory, "registration", &packed,
                      PACKED_REGISTRATION_HEADER + config_size + path_size);
}

static int register_stream(const char *cache, const char *snapshot, int source_fd,
    const char *host_path,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t capacity, uint64_t max_bytes,
    char stream[33], int *directory_fd, int *bitmap_fd,
    LatKeyJournalIdentity *identity, char *error, size_t error_size)
{
    stream[0] = 0;
    if (directory_fd) *directory_fd = -1;
    if (bitmap_fd) *bitmap_fd = -1;
    uint8_t config[LATCD_JOURNAL_CONFIG_LIMIT];
    struct stat st;
    int seals = fcntl(config_fd, F_GET_SEALS);
    if (!capacity || capacity > (bitmap_fd ? LAT_KEY_BITMAP_MAX_SPAN : LAT_KEY_JOURNAL_MAX_SLOTS) ||
        seals < 0 || (seals & (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK)) !=
        (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK) ||
        fstat(config_fd, &st) || st.st_size <= 0 || (uint64_t)st.st_size > sizeof(config) ||
        !read_exact(config_fd, config, st.st_size))
        return fail(error, error_size, "invalid journal capacity or unsealed configuration");
    size_t config_size = st.st_size;
    LatTranslationConfig decoded;
    Registration record = { .magic = "LATJREG1", .capacity = capacity };
    if (bitmap_fd) {
        const char *magic = host_path ? "LATJREG5" : "LATJREG2";
        memcpy(record.magic, magic, sizeof(record.magic));
    }
    memcpy(record.identity.build_sha256, build, 32);
    memcpy(record.identity.codegen_sha256, codegen, 32);
    memcpy(record.identity.source_sha256, source_sha, 32);
    if (lat_translation_config_decode(config, config_size, build, &decoded, error, error_size) ||
        lat_translation_config_digest(&decoded, record.identity.config_sha256, error, error_size))
        return -1;
    if (decoded.guest_abi != LAT_CONFIG_ABI_X86_64)
        return fail(error, error_size, "journal source requires x86-64 configuration");
    int root = root_open(cache, true);
    if (root < 0) return fail(error, error_size, "cannot create journal store");
    int source_mode = source_fd < 0 ? -1 : fcntl(source_fd, F_GETFL);
    bool source_ok = source_fd < 0 ? !stat(snapshot, &st) :
        source_mode >= 0 && (source_mode & O_ACCMODE) == O_RDONLY &&
        !fstat(source_fd, &st) && (uint64_t)st.st_size <= LATCD_JOURNAL_MAX_SOURCE_BYTES;
    if (!lock_store(root, LOCK_EX) || !source_ok ||
        !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(root);
        return fail(error, error_size, "cannot lock journal store or stat snapshot");
    }
    char name[33];
    if (bitmap_fd) {
        set_bitmap_epoch(&record);
        hex(record.identity.epoch, 16, name);
        int existing = directory_at(root, name, false);
        if (existing >= 0) {
            *bitmap_fd = reuse_bitmap(existing, name, &record, st.st_size,
                                      max_bytes, error, error_size);
            close(existing);
            close(root);
            if (*bitmap_fd < 0) return -1;
            if (identity) *identity = record.identity;
            memcpy(stream, name, sizeof(name));
            return 0;
        }
        if (errno != ENOENT) {
            close(root);
            return fail(error, error_size, "cannot open existing bitmap stream");
        }
    }
    JournalInventory inventory;
    if (scan(root, build, codegen, max_bytes, &inventory, bitmap_fd != NULL,
             NULL, NULL, error, error_size) ||
        (bitmap_fd ? inventory.bitmaps >= LATCD_JOURNAL_MAX_BITMAPS :
                     inventory.slots >= LATCD_JOURNAL_MAX_STREAMS)) {
        close(root);
        return fail(error, error_size, "journal store invalid or full");
    }
    uint64_t needed = (host_path ? PACKED_REGISTRATION_HEADER : sizeof(record)) +
                      config_size + stream_storage(&record);
    uint64_t bound_size = host_path ? strlen(host_path) : (uint64_t)st.st_size;
    if (bound_size > max_bytes || needed > max_bytes - bound_size ||
        inventory.bytes > max_bytes - bound_size - needed) {
        close(root);
        return fail(error, error_size, "journal byte quota exceeded");
    }
    uint8_t nonce[16];
    ssize_t random;
    do { random = getrandom(nonce, sizeof(nonce), 0); } while (random < 0 && errno == EINTR);
    if (random != sizeof(nonce)) { close(root); return fail(error, error_size, "cannot allocate journal epoch"); }
    char temporary[33];
    hex(nonce, sizeof(nonce), temporary);
    int parent = root;
    if (bitmap_fd) {
        /* A killed registrar must not leave an incomplete visible stream. */
        parent = directory_at(root, ".staging", true);
        if (parent < 0) { close(root); return fail(error, error_size, "cannot open journal staging area"); }
    } else {
        memcpy(record.identity.epoch, nonce, sizeof(nonce));
        memcpy(name, temporary, sizeof(name));
    }
    if (mkdirat(parent, temporary, 0700)) {
        if (parent != root) close(parent);
        close(root);
        return fail(error, error_size, "cannot create journal stream");
    }
    int directory = directory_at(parent, temporary, false);
    bool ok = directory >= 0;
    if (ok && !host_path) {
        ok = (source_fd >= 0 ? copy_bound_source(source_fd, &st, directory, source_sha) :
            !linkat(AT_FDCWD, snapshot, directory, "source", 0) &&
            !fchmodat(directory, "source", 0400, 0)) &&
            write_file(directory, "config", config, config_size);
    }
    int bitmap = -1;
    if (ok && bitmap_fd) {
        bitmap = host_path ?
            lat_key_bitmap_stage_at(directory, "keys", capacity,
                &record.identity, registration_flags(), error, error_size) :
            lat_key_bitmap_create_mode_at(directory, "keys", capacity,
                &record.identity, registration_flags(), error, error_size);
        ok = bitmap >= 0;
    } else if (ok) {
        LatKeyJournal journal;
        ok = !lat_key_journal_create_at(directory, "keys", capacity, &record.identity,
                                       &journal, error, error_size);
        if (ok) {
            ok = !fsync(journal.fd);
            lat_key_journal_close(&journal);
        }
    }
    if (ok && host_path) {
        int registration = stage_packed_registration(directory, &record, config,
                                                     config_size, host_path, bound_size);
        ok = registration >= 0 && sync_staged_files(bitmap, registration);
        if (registration >= 0 && close(registration)) ok = false;
    } else if (ok) {
        ok = write_file(directory, "registration", &record, sizeof(record));
    }
    ok = ok && !fsync(directory);
    bool published = bitmap_fd && ok && !renameat(parent, temporary, root, name);
    ok = ok && (!bitmap_fd || published) && !fsync(root) &&
         (parent == root || !fsync(parent));
    if (!ok && !published && directory >= 0) {
        unlinkat(directory, "registration", 0); unlinkat(directory, "keys", 0);
        unlinkat(directory, "config", 0); unlinkat(directory, "source", 0);
    }
    if (ok && directory_fd) *directory_fd = directory;
    else if (directory >= 0) close(directory);
    if (ok && bitmap_fd) *bitmap_fd = bitmap;
    else if (bitmap >= 0) close(bitmap);
    if (!ok && !published) unlinkat(parent, temporary, AT_REMOVEDIR);
    if (parent != root) close(parent);
    close(root);
    if (!ok) return fail(error, error_size, "cannot persist journal registration");
    if (identity) *identity = record.identity;
    memcpy(stream, name, sizeof(name));
    return 0;
}

int latcd_journal_register(const char *cache, const char *snapshot,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t capacity, uint64_t max_bytes,
    char stream[33], char *error, size_t error_size)
{
    return register_stream(cache, snapshot, -1, NULL, source_sha, build, codegen, config_fd,
                           capacity, max_bytes, stream, NULL, NULL, NULL, error, error_size);
}

int latcd_journal_register_capability(const char *cache, const char *snapshot,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t capacity, uint64_t max_bytes,
    char stream[33], int *directory_fd, char *error, size_t error_size)
{
    if (!directory_fd) {
        errno = EINVAL;
        return fail(error, error_size, "missing journal directory output");
    }
    return register_stream(cache, snapshot, -1, NULL, source_sha, build, codegen, config_fd,
                           capacity, max_bytes, stream, directory_fd, NULL, NULL, error, error_size);
}

int latcd_journal_register_bitmap(const char *cache, const char *snapshot,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t span, uint64_t max_bytes,
    char stream[33], int *bitmap_fd, char *error, size_t error_size)
{
    if (!bitmap_fd) return fail(error, error_size, "missing journal bitmap output");
    return register_stream(cache, snapshot, -1, NULL, source_sha, build, codegen, config_fd,
                           span, max_bytes, stream, NULL, bitmap_fd, NULL, error, error_size);
}

int latcd_journal_register_bitmap_source(const char *cache, int source_fd,
    const char *host_path,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t span, uint64_t max_bytes, LatKeyJournalIdentity *identity,
    char stream[33], int *bitmap_fd, char *error, size_t error_size)
{
    if (source_fd < 0 || !bitmap_fd || !identity ||
        (host_path && (host_path[0] != '/' || strlen(host_path) >= PATH_MAX))) {
        return fail(error, error_size, "invalid local bitmap registration arguments");
    }
    return register_stream(cache, NULL, source_fd, host_path, source_sha, build, codegen, config_fd,
                           span, max_bytes, stream, NULL, bitmap_fd, identity, error, error_size);
}
