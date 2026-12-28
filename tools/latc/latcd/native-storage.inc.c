/* Native cache identity and stable snapshots for incremental compilation. */

static int native_identity_from_fd(int fd, LatcdNativeIdentity *identity,
                                   char *error, size_t error_size)
{
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_uid != geteuid() || status.st_nlink != 1 ||
        (status.st_mode & 0222) || status.st_size <= 0) {
        return fail(error, error_size,
                    "cannot inspect canonical native image: %s",
                    strerror(errno ? errno : ENOEXEC));
    }
    char *sha256 = cached_fd_digest(fd);
    if (!sha256) {
        return fail(error, error_size, "cannot hash canonical native image");
    }
    g_strlcpy(identity->sha256, sha256, sizeof(identity->sha256));
    g_free(sha256);
    identity->size = status.st_size;
    return 0;
}

static int native_manifest_valid(const LatcdConfig *config,
                                 const LatcdCurrentManifest *manifest,
                                 char *error, size_t error_size)
{
    char *path = g_build_filename(config->cache_dir, manifest->native, NULL);
    int fd = open_cached_file(path, UINT64_MAX, error, error_size);
    g_free(path);
    if (fd < 0) return -1;
    LatcdNativeIdentity identity;
    int result = native_identity_from_fd(fd, &identity, error, error_size);
    close(fd);
    if (result) return -1;
    if (!manifest->native_sha256 ||
        strcmp(identity.sha256, manifest->native_sha256) ||
        (manifest->native_size && identity.size != manifest->native_size)) {
        return fail(error, error_size, "current native identity mismatch");
    }
    return 0;
}

static int snapshot_current_pair(const LatcdConfig *config,
                                 const LatcdCurrentManifest *manifest,
                                 const uint8_t digest[32], const char *temporary,
                                 char **native, char **module,
                                 char *error, size_t error_size)
{
    /* Caller holds cache_lock. Old manifests have no proof for plan dedup. */
    if (!manifest->module_sha256 && !manifest->native_sha256) return 0;
    if (!manifest->module_sha256 || !manifest->native_sha256) {
        return fail(error, error_size, "incomplete module/native pair digests");
    }
    if (strlen(manifest->module_sha256) != 64 ||
        strlen(manifest->native_sha256) != 64) {
        return fail(error, error_size, "invalid module/native pair digests");
    }
    uint8_t config_digest[32];
    if (!manifest->config_sha256 ||
        !digest_from_hex(manifest->config_sha256, config_digest)) {
        return 0;
    }
    char *module_path = g_build_filename(config->cache_dir, manifest->module, NULL);
    char *native_path = g_build_filename(config->cache_dir, manifest->native, NULL);
    int native_fd = open_cached_file(native_path, config->file_size_limit,
                                     error, error_size);
    int module_fd = native_fd >= 0 ? open_cached_file(
        module_path, config->file_size_limit, error, error_size) : -1;
    g_free(module_path);
    g_free(native_path);
    if (module_fd < 0) {
        if (native_fd >= 0) close(native_fd);
        return -1;
    }
    /* Pin both members of one selected generation before releasing the lock. */
    pthread_mutex_unlock(&cache_lock);
    int result = snapshot_cached_fd(native_fd, temporary, native,
                                    error, error_size);
    if (!result) result = snapshot_cached_fd(module_fd, temporary, module,
                                             error, error_size);
    close(native_fd);
    close(module_fd);
    if (!result && (chmod(*native, 0400) || chmod(*module, 0400))) {
        result = fail(error, error_size, "cannot protect module/native snapshots");
    }
    char *module_sha = !result ? cached_file_digest(*module) : NULL;
    char *native_sha = !result ? cached_file_digest(*native) : NULL;
    LatAotModuleInfoV2 info;
    LatNativeImageHeaderV2 native_header;
    bool native_valid = native_sha && !strcmp(native_sha, manifest->native_sha256);
    if (!result && (!module_sha ||
        strcmp(module_sha, manifest->module_sha256))) {
        result = fail(error, error_size, "module/native pair snapshot mismatch: module digest");
    } else if (!result && !native_valid) {
        result = fail(error, error_size, "module/native pair snapshot mismatch: native digest");
    } else if (!result && !cached_module_inspect(*module, digest,
                                                  config_digest, &info)) {
        result = fail(error, error_size,
                      "module/native pair snapshot mismatch: module configuration");
    } else if (!result &&
               (lat_native_image_inspect_file(*native, &native_header,
                                              error, error_size) ||
                !(native_header.flags & LAT_NATIVE_IMAGE_CONFIG_VERIFIED) ||
                memcmp(native_header.translation_config_sha256,
                       config_digest, sizeof(config_digest)))) {
        result = fail(error, error_size,
                      "module/native pair snapshot mismatch: native configuration");
    }
    g_free(module_sha);
    g_free(native_sha);
    pthread_mutex_lock(&cache_lock);
    if (result) {
        if (*native) unlink(*native);
        if (*module) unlink(*module);
        g_clear_pointer(native, g_free);
        g_clear_pointer(module, g_free);
    }
    return result;
}
