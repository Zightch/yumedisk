#ifndef YUMEDISK_IMG_IO_H
#define YUMEDISK_IMG_IO_H

#include "../../common.h"

#include <stddef.h>
#include <stdint.h>

#define IMG_MAX_PATH_BYTES 4096U

typedef struct img_io img_io;
typedef struct img_io_options img_io_options;

struct img_io_options {
    const char* path;
    uint32_t sector_size;
    int has_create_size;
    uint64_t create_size_bytes;
};

struct img_io {
    void* context;
    uint64_t size_bytes;
    mkfs_status (*read_at)(img_io* io, uint64_t offset, void* data, size_t length);
    mkfs_status (*write_at)(img_io* io, uint64_t offset, const void* data, size_t length);
    mkfs_status (*fill_range)(img_io* io, uint64_t offset, uint64_t length, uint8_t value);
    mkfs_status (*grow)(img_io* io, uint64_t size_bytes);
    mkfs_status (*shrink)(img_io* io, uint64_t size_bytes);
    mkfs_status (*flush)(img_io* io);
    void (*close)(img_io* io);
};

mkfs_status img_io_read_at(img_io* io, uint64_t offset, void* data, size_t length);
mkfs_status img_io_write_at(img_io* io, uint64_t offset, const void* data, size_t length);
mkfs_status img_io_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value);
mkfs_status img_io_grow(img_io* io, uint64_t size_bytes);
mkfs_status img_io_shrink(img_io* io, uint64_t size_bytes);
mkfs_status img_io_flush(img_io* io);
void img_io_close(img_io* io);

mkfs_status img_stdio_file_open(const img_io_options* options, img_io* io);

#endif
