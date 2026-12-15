#ifndef LAT_AOT_V2_GUEST_ELF_MAP_H
#define LAT_AOT_V2_GUEST_ELF_MAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LAT_GUEST_ELF_MAX_EXEC_RANGES 16

typedef struct LatGuestElfRangeV2 {
    uint64_t begin;
    uint64_t end;
} LatGuestElfRangeV2;

typedef struct LatGuestElfInfoV2 {
    uint64_t device;
    uint64_t inode;
    uint8_t source_sha256[32];
    uint16_t elf_type;
    uint16_t exec_range_count;
    bool initial_exec_reservation;
    uint64_t preferred_base;
    uint64_t load_bias;
    uint64_t guest_begin;
    uint64_t guest_end;
    /* Page ranges track mapping invalidation; exact ranges admit source keys. */
    LatGuestElfRangeV2 exec_ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];
    LatGuestElfRangeV2 exact_exec_ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];
    LatGuestElfRangeV2 exec_file_ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES];
} LatGuestElfInfoV2;

typedef struct LatGuestElfTrackerV2 LatGuestElfTrackerV2;
struct stat;

/* Look up an already-verified digest. Callers must recheck the fd. */
bool lat_guest_cached_digest_v2(const char *cache, const struct stat *status,
                                bool native_module, uint8_t digest[32]);

/* A hint only selects work. Verify the actual PE digest before opening it. */
bool lat_guest_pe_preparation_hint_v2(const char *cache,
                                     const struct stat *status,
                                     uint8_t digest[32]);

/* Return zero only if the live executable pages match; EAGAIN permits retry. */
typedef int (*LatGuestElfVerifyReservationV2)(int fd,
                                              const LatGuestElfInfoV2 *info,
                                              void *opaque);

int lat_guest_elf_inspect_mapping_v2(int fd, uint64_t guest_start,
                                     uint64_t mapping_size,
                                     uint64_t file_offset,
                                     uint64_t page_size,
                                     LatGuestElfInfoV2 *info,
                                     char *error, size_t error_size);

size_t lat_guest_elf_project_exec_v2(const LatGuestElfInfoV2 *info,
                                    uint64_t guest_start, uint64_t mapping_size,
                                    uint64_t file_offset,
                                    LatGuestElfRangeV2 ranges[LAT_GUEST_ELF_MAX_EXEC_RANGES]);

LatGuestElfTrackerV2 *lat_guest_elf_tracker_new_v2(void);
void lat_guest_elf_set_cache_directory_v2(const char *directory);
void lat_guest_elf_tracker_free_v2(LatGuestElfTrackerV2 *tracker);
int lat_guest_elf_tracker_note_v2(LatGuestElfTrackerV2 *tracker, int fd,
                                  uint64_t guest_start,
                                  uint64_t mapping_size,
                                  uint64_t file_offset,
                                  uint64_t page_size,
                                  LatGuestElfVerifyReservationV2 verify,
                                  void *opaque,
                                  const LatGuestElfInfoV2 **info,
                                  int *added, char *error,
                                  size_t error_size);
size_t lat_guest_elf_tracker_count_v2(const LatGuestElfTrackerV2 *tracker);
const LatGuestElfInfoV2 *lat_guest_elf_tracker_get_v2(
    const LatGuestElfTrackerV2 *tracker, size_t index);
size_t lat_guest_elf_tracker_remove_range_v2(LatGuestElfTrackerV2 *tracker,
                                              uint64_t guest_start,
                                              uint64_t mapping_size);

#endif
