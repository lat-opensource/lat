#ifndef LATCD_PRECOMPILE_H
#define LATCD_PRECOMPILE_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct LatcdPrecompileDependency {
    char *guest_path;
    char *host_path;
    char source_sha256[65];
    char *tbset_path;
    int offline_client;
    int offline_tbset;
    uint64_t static_tb_keys;
    uint64_t accepted_sequence;
    bool startup;
    int analysis_status;
    char *analysis_error;
} LatcdPrecompileDependency;

int latcd_precompile_collect(const char *rootfs, const char *guest_path,
                             GPtrArray **dependencies,
                             char *error, size_t error_size);
void latcd_precompile_dependency_free(gpointer pointer);
bool latcd_offline_cfg_reuse_enabled(void);
unsigned latcd_offline_lookahead(void);

int latcd_run_precompile(const char *socket_path, const char *rootfs,
                         const char *compiler, const char *guest_path,
                         uint32_t jobs);
int latcd_run_precompile_configured(const char *socket_path, const char *rootfs,
    const char *compiler, const char *guest_path, uint32_t jobs, int config_fd,
    const char *expected_source, uint64_t *published_sequence);
int latcd_run_precompile_manifest(const char *socket_path, const char *rootfs,
    const char *compiler, const char *manifest, uint32_t jobs, int config_fd);

#endif
