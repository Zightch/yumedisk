#ifndef YUMEDISK_MKFS_BACKEND_IO_IO_H
#define YUMEDISK_MKFS_BACKEND_IO_IO_H

#include "../../common.h"

#include <stddef.h>
#include <stdint.h>

#define MKFS_MAX_PATH_BYTES 4096U

typedef struct mkfs_backend_io mkfs_backend_io;

typedef struct mkfs_backend_io_options {
    const char* path;
    uint32_t sector_size;
    int has_create_size;
    uint64_t create_size_bytes;
} mkfs_backend_io_options;

struct mkfs_backend_io {
    void* context;
    uint64_t size_bytes;
    mkfs_status (*read_at)(mkfs_backend_io* io, uint64_t offset, void* data, size_t length);
    mkfs_status (*write_at)(mkfs_backend_io* io, uint64_t offset, const void* data, size_t length);
    mkfs_status (*fill_range)(mkfs_backend_io* io, uint64_t offset, uint64_t length, uint8_t value);
    mkfs_status (*grow)(mkfs_backend_io* io, uint64_t size_bytes);
    mkfs_status (*shrink)(mkfs_backend_io* io, uint64_t size_bytes);
    mkfs_status (*flush)(mkfs_backend_io* io);
    void (*close)(mkfs_backend_io* io);
};

mkfs_status mkfs_backend_io_read_at(mkfs_backend_io* io, uint64_t offset, void* data, size_t length);
mkfs_status mkfs_backend_io_write_at(mkfs_backend_io* io, uint64_t offset, const void* data, size_t length);
mkfs_status mkfs_backend_io_fill_range(mkfs_backend_io* io, uint64_t offset, uint64_t length, uint8_t value);
mkfs_status mkfs_backend_io_grow(mkfs_backend_io* io, uint64_t size_bytes);
mkfs_status mkfs_backend_io_shrink(mkfs_backend_io* io, uint64_t size_bytes);
mkfs_status mkfs_backend_io_flush(mkfs_backend_io* io);
void mkfs_backend_io_close(mkfs_backend_io* io);

mkfs_status mkfs_backend_stdio_file_open(const mkfs_backend_io_options* options, mkfs_backend_io* io);

#endif
