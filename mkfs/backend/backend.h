#ifndef YUMEDISK_MKFS_BACKEND_H
#define YUMEDISK_MKFS_BACKEND_H

#include "../io.h"

typedef struct mkfs_raw_file_options {
    const char* path;
    uint32_t sector_size;
    int has_create_size;
    uint64_t create_size_bytes;
} mkfs_raw_file_options;

mkfs_status mkfs_raw_file_open(const mkfs_raw_file_options* options, mkfs_io* io);

#endif
