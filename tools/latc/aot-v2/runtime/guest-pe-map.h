#ifndef LAT_AOT_V2_GUEST_PE_MAP_H
#define LAT_AOT_V2_GUEST_PE_MAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

#define LAT_GUEST_PE_MAX_EXEC_RANGES 96

typedef struct LatGuestPeRangeV2 {
    uint64_t begin;
    uint64_t end;
} LatGuestPeRangeV2;

typedef struct LatGuestPeInfoV2 {
    uint8_t source_sha256[32];
    uint32_t nt_offset;
    uint32_t entry_rva;
    uint32_t image_size;
    uint64_t preferred_base;
    uint64_t guest_base;
    uint16_t machine;
    uint16_t exec_range_count;
    LatGuestPeRangeV2 exec_ranges[LAT_GUEST_PE_MAX_EXEC_RANGES];
} LatGuestPeInfoV2;

typedef struct LatGuestPeSourceV2 {
    uint8_t sha256[32];
    uint64_t guest_base;
    uint32_t rva;
    uint64_t guest_begin;
    uint64_t guest_end;
    uint16_t machine;
} LatGuestPeSourceV2;

typedef struct LatGuestPeTrackerV2 LatGuestPeTrackerV2;

/* Returns candidate ranges without hashing. Verify the live mapping first. */
int lat_guest_pe_inspect_mapping_v2(int fd, uint64_t guest_start,
                                    uint64_t mapping_size, uint64_t file_offset,
                                    LatGuestPeInfoV2 *info, struct stat *file_stat,
                                    char *error, size_t error_size);

int lat_guest_pe_inspect_image_v2(int fd, uint64_t guest_base,
                                  uint64_t mapping_size, LatGuestPeInfoV2 *info,
                                  struct stat *file_stat,
                                  char *error, size_t error_size);

bool lat_guest_pe_same_file_v2(const struct stat *left, const struct stat *right);

/* cached_sha256 must come from a verified mapping with the same file snapshot. */
int lat_guest_pe_identify_v2(int fd, const struct stat *file_stat,
                             const uint8_t *cached_sha256, LatGuestPeInfoV2 *info,
                             char *error, size_t error_size);

/* The caller synchronizes access and invalidates ranges on guest mapping changes. */
LatGuestPeTrackerV2 *lat_guest_pe_tracker_new_v2(void);
void lat_guest_pe_tracker_free_v2(LatGuestPeTrackerV2 *tracker);
void lat_guest_pe_tracker_note_v2(LatGuestPeTrackerV2 *tracker,
                                  const LatGuestPeInfoV2 *info);
bool lat_guest_pe_tracker_lookup_v2(const LatGuestPeTrackerV2 *tracker,
                                    uint64_t pc, LatGuestPeSourceV2 *source);
size_t lat_guest_pe_tracker_remove_range_v2(LatGuestPeTrackerV2 *tracker,
                                             uint64_t start, uint64_t size);

#endif
