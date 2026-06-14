#ifndef YUMEDISK_MKFS_IO_H
#define YUMEDISK_MKFS_IO_H

#include "mkfs.h"

mkfs_status mkfs_file_open(const mkfs_options* options, mkfs_file* file);
void mkfs_file_close(mkfs_file* file);
mkfs_status mkfs_file_write_at(mkfs_file* file, uint64_t offset, const void* data, size_t length);
mkfs_status mkfs_file_read_at(mkfs_file* file, uint64_t offset, void* data, size_t length);
mkfs_status mkfs_file_zero_range(mkfs_file* file, uint64_t offset, uint64_t length);
mkfs_status mkfs_file_flush(mkfs_file* file);

#endif
