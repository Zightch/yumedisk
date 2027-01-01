#ifndef YUMEDISK_MKFS_LOADER_H
#define YUMEDISK_MKFS_LOADER_H

#ifdef __cplusplus
extern "C" {
#endif


#include <img/img_instance.h>
#include <img/img_plugin.h>
#include <img/img_status.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MKFS_FORMAT_NAME_MAX 64

img_status mkfs_format_name_normalize(
    const char* input,
    char* output,
    size_t output_size);

img_status mkfs_open_explicit_format(
    const char* format_name,
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_instance* out_io,
    img_open_result* out_result,
    char* error,
    size_t error_size);

img_status mkfs_open_auto_format(
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_instance* out_io,
    img_open_result* out_result,
    char* error,
    size_t error_size);

img_status mkfs_list_plugins(
    FILE* stream,
    char* error,
    size_t error_size);

#ifdef __cplusplus
}
#endif

#endif
