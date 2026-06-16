#ifndef YUMEDISK_IMG_FILE_H
#define YUMEDISK_IMG_FILE_H

#include "../io/io.h"

typedef struct img_file img_file;

struct img_file {
    void* context;
    uint64_t size_bytes;
    mkfs_status (*read_at)(img_file* file, uint64_t offset, void* data, size_t length);
    mkfs_status (*write_at)(img_file* file, uint64_t offset, const void* data, size_t length);
    mkfs_status (*fill_range)(img_file* file, uint64_t offset, uint64_t length, uint8_t value);
    mkfs_status (*flush)(img_file* file);
    void (*close)(img_file* file);
};

mkfs_status img_file_read_at(img_file* file, uint64_t offset, void* data, size_t length);
mkfs_status img_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length);
mkfs_status img_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value);
mkfs_status img_file_flush(img_file* file);
void img_file_close(img_file* file);

#endif
