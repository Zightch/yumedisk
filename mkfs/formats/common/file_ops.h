#ifndef YUMEDISK_MKFS_FORMATS_COMMON_FILE_OPS_H
#define YUMEDISK_MKFS_FORMATS_COMMON_FILE_OPS_H

#include <stdint.h>
#include <stdio.h>

/*
 * Private helpers shared by the first-party format plugins.  They cover only
 * the file actions that C11 stdio cannot express: UTF-8 paths on Windows,
 * 64-bit positioning, truncation and the persistence barrier.  Plugins keep
 * their own FILE* and call stdio directly for ordinary opens, reads, writes
 * and buffer flushes.
 */

FILE* mkfs_file_open_utf8(const char* path, const char* mode);
int mkfs_file_seek(FILE* stream, uint64_t offset, int whence);
int mkfs_file_tell(FILE* stream, uint64_t* offset);
int mkfs_file_size(FILE* stream, uint64_t* size_bytes);
int mkfs_file_truncate(FILE* stream, uint64_t size_bytes);
int mkfs_file_sync(FILE* stream);

#endif
