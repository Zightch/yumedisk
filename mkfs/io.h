#ifndef YUMEDISK_MKFS_IO_H
#define YUMEDISK_MKFS_IO_H

#include "common.h"

#include <stddef.h>
#include <stdint.h>

#define MKFS_MAX_PATH_BYTES 4096U

typedef struct mkfs_io mkfs_io;

struct mkfs_io {
    void* context;
    uint64_t size_bytes;
    mkfs_status (*read_at)(mkfs_io* io, uint64_t offset, void* data, size_t length);
    mkfs_status (*write_at)(mkfs_io* io, uint64_t offset, const void* data, size_t length);
    mkfs_status (*byte_range)(mkfs_io* io, uint64_t offset, uint64_t length, uint8_t num);
    mkfs_status (*flush)(mkfs_io* io);
    void (*close)(mkfs_io* io);
};

const char* mkfs_status_string(mkfs_status status);

mkfs_status mkfs_io_read_at(mkfs_io* io, uint64_t offset, void* data, size_t length);
mkfs_status mkfs_io_write_at(mkfs_io* io, uint64_t offset, const void* data, size_t length);
mkfs_status mkfs_io_byte_range(mkfs_io* io, uint64_t offset, uint64_t length, uint8_t num);
mkfs_status mkfs_io_flush(mkfs_io* io);
void mkfs_io_close(mkfs_io* io);

#endif
