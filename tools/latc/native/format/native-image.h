#ifndef LATC_NATIVE_IMAGE_READER_H
#define LATC_NATIVE_IMAGE_READER_H

#include "lat-native-image.h"

#include <stdbool.h>
#include <stddef.h>

int lat_native_image_validate(const void *data, size_t size,
                              char *error, size_t error_size);
int lat_native_image_validate_private(const void *data, size_t size,
                                      int guest_fd, const uint8_t digest[32],
                                      char *error, size_t error_size);
int lat_native_image_inspect_file(const char *path,
                                  LatNativeImageHeaderV2 *header,
                                  char *error, size_t error_size);
int lat_native_image_mark_x86_static_file(const char *path,
                                          char *error, size_t error_size);
int lat_native_image_merge_files(const char *base_path,
                                 const char *delta_path,
                                 const char *output_path,
                                 char *error, size_t error_size);
int lat_native_image_merge_private(const char *base_path, const char *delta_path,
                                   const char *output_path, int guest_fd,
                                   const uint8_t digest[32], bool materialize,
                                   char *error, size_t error_size);
int lat_native_image_materialize_private(const char *path, const char *output_path,
                                         int guest_fd, const uint8_t digest[32],
                                         char *error, size_t error_size);
/* Caller releases *output with free(). The result is byte-identical to the
 * file merge path and remains subject to the same quarantine checks. */
int lat_native_image_merge_memory(const void *base_data, size_t base_size,
                                  const void *delta_data, size_t delta_size,
                                  void **output, size_t *output_size,
                                  char *error, size_t error_size);

#endif
