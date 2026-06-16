#ifndef YUMEDISK_MKFS_BACKEND_IO_H
#define YUMEDISK_MKFS_BACKEND_IO_H

#include "../io.h"

typedef struct mkfs_io_options {
    const char* path;
    uint32_t sector_size;
    int has_create_size;
    uint64_t create_size_bytes;
} mkfs_io_options;

mkfs_status mkfs_io_open(const mkfs_io_options* options, mkfs_io* io);

#endif
