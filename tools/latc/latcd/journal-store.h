#ifndef LATCD_JOURNAL_STORE_H
#define LATCD_JOURNAL_STORE_H

#include "lat-key-journal.h"
#include <glib.h>

#define LATCD_JOURNAL_MAX_STREAMS 128u
#define LATCD_JOURNAL_MAX_BITMAPS 512u
#define LATCD_JOURNAL_CONFIG_LIMIT 4096u
#define LATCD_JOURNAL_DEFAULT_BYTES (UINT64_C(16) << 30)
#define LATCD_JOURNAL_MAX_SOURCE_BYTES (UINT64_C(1) << 30)
#define LATCD_JOURNAL_SOURCE_PATH "source-path"

/* snapshot is a daemon-owned verified copy, never the producer's original.
 * Functions perform I/O; callers must not hold translation/service/cache locks.
 * Registration/recovery do not accept keys or authorize config compatibility.
 */
int latcd_journal_register(const char *cache, const char *snapshot,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t capacity, uint64_t max_bytes,
    char stream[33], char *error, size_t error_size);
/* Returns ownership of a CLOEXEC stream directory, not the cache/root directory.
 * Fork children close inherited writers and open a fresh OFD via this directory.
 */
int latcd_journal_register_capability(const char *cache, const char *snapshot,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t capacity, uint64_t max_bytes,
    char stream[33], int *directory_fd, char *error, size_t error_size);
/* Prepare or reuse an identity-bound bitmap and return its leased writer fd.
 * Only a trusted host caller may map and close it. A live fd or mapping prevents
 * collection of that bitmap. The verified snapshot may be unlinked on success.
 */
int latcd_journal_register_bitmap(const char *cache, const char *snapshot,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t span, uint64_t max_bytes,
    char stream[33], int *bitmap_fd, char *error, size_t error_size);
/* Local host producer entry. A non-null host_path records the original ELF
 * path instead of copying the read-only source into protected staging.
 */
int latcd_journal_register_bitmap_source(const char *cache, int source_fd,
    const char *host_path,
    const uint8_t source_sha[32], const uint8_t build[32], const uint8_t codegen[32],
    int config_fd, uint64_t span, uint64_t max_bytes, bool pe32, LatKeyJournalIdentity *identity,
    char stream[33], int *bitmap_fd, char *error, size_t error_size);
int latcd_journal_prepare_root(const char *cache);
/* Bind the first effective snapshot without replacing a concurrent winner. */
int latcd_journal_bind_deferred_config(const char *cache, const void *bytes,
    size_t size);
/* Shared producer / exclusive collector lease on the bound configuration. */
int latcd_journal_open_deferred_config(const char *cache, bool collect);
int latcd_journal_recover(const char *cache, const uint8_t build[32],
    const uint8_t codegen[32], uint64_t max_bytes, unsigned *count,
    char *error, size_t error_size);
/* Read the exact config bound to the verified stream registration. */
int latcd_journal_read_config(int directory, const char *stream,
    const uint8_t build[32], const uint8_t codegen[32],
    uint8_t config[LATCD_JOURNAL_CONFIG_LIMIT], size_t *config_size,
    uint8_t source_sha[32], char *error, size_t error_size);
/* Map a previously registered source using a host-private fd table. */
int latcd_journal_map_bitmap(int directory, const char *stream,
    const uint8_t build[32], const uint8_t codegen[32], const uint8_t config_digest[32],
    LatKeyBitmap *bitmap, uint8_t source_sha[32], bool *packed,
    char *error, size_t error_size);
/* Copy committed records into per-stream received.tbset, atomically preserving
 * prior received keys. This is quarantined receipt, NOT compile admission or a
 * protocol accepted/published sequence. Sources and executable RVAs are checked.
 */
int latcd_journal_collect(const char *cache, const uint8_t build[32],
    const uint8_t codegen[32], uint64_t max_bytes, unsigned *count,
    uint64_t *received_keys, GHashTable *unavailable, char *error,
    size_t error_size);
/* Open a collected stream's source: 0 with fd, 1 if the original path is no
 * longer usable, -1 on error. The caller owns the fd on success.
 */
int latcd_journal_open_receipt_source(int directory, int *source, bool *path_backed);
/* Append one executable key to the unique live epoch selected by journal_id.
 * source_fd and sealed config_fd must match the persisted registration.
 */
int latcd_journal_append(const char *cache, uint64_t journal_id,
    int source_fd, int config_fd, const uint8_t build[32],
    const uint8_t codegen[32], const LatTbKey *key, uint8_t source_sha[32],
    uint64_t *slot, char *error, size_t error_size);

#endif
