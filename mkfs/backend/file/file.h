#ifndef YUMEDISK_MKFS_BACKEND_FILE_FILE_H
#define YUMEDISK_MKFS_BACKEND_FILE_FILE_H

#include "../io/io.h"

typedef struct mkfs_file mkfs_file;

struct mkfs_file {
    void* context;
    uint64_t size_bytes;
    mkfs_status (*read_at)(mkfs_file* file, uint64_t offset, void* data, size_t length);
    mkfs_status (*write_at)(mkfs_file* file, uint64_t offset, const void* data, size_t length);
    mkfs_status (*fill_range)(mkfs_file* file, uint64_t offset, uint64_t length, uint8_t value);
    mkfs_status (*flush)(mkfs_file* file);
    void (*close)(mkfs_file* file);
};

mkfs_status mkfs_file_read_at(mkfs_file* file, uint64_t offset, void* data, size_t length);
mkfs_status mkfs_file_write_at(mkfs_file* file, uint64_t offset, const void* data, size_t length);
mkfs_status mkfs_file_fill_range(mkfs_file* file, uint64_t offset, uint64_t length, uint8_t value);
mkfs_status mkfs_file_flush(mkfs_file* file);
void mkfs_file_close(mkfs_file* file);

#endif
