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

/* Called for each regular file whose path ends with suffix (ASCII
 * case-insensitive).  Return 0 to continue; any non-zero value stops the
 * enumeration and is returned by mkfs_file_list_directory. */
typedef int (*mkfs_dir_entry_callback)(const char* path, void* user);

/* Enumerate regular files directly inside directory.  Returns 0 when the
 * enumeration completes, the non-zero callback value when stopped early, or
 * -1 when the directory cannot be read. */
int mkfs_file_list_directory(
    const char* directory,
    const char* suffix,
    mkfs_dir_entry_callback callback,
    void* user);

#endif
