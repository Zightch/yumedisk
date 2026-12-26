#ifndef YUMEDISK_MKFS_FORMATS_VMDK_HOST_H
#define YUMEDISK_MKFS_FORMATS_VMDK_HOST_H

#ifdef __cplusplus
extern "C" {
#endif

#include <img/img_status.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Plugin-private host file object.  VMDK sparse data and metadata live in a
 * single host file in phase 1; later phases reuse this object for each extent
 * file.  The plugin owns and closes the stream.
 */
typedef struct vmdk_host {
    FILE* stream;
    uint64_t size_bytes;
    int read_only;
} vmdk_host;

img_status vmdk_host_read_at(
    const vmdk_host* host,
    uint64_t offset,
    void* data,
    size_t length);
img_status vmdk_host_write_at(
    const vmdk_host* host,
    uint64_t offset,
    const void* data,
    size_t length);
img_status vmdk_host_fill_range(
    const vmdk_host* host,
    uint64_t offset,
    uint64_t length,
    uint8_t value);
img_status vmdk_host_resize(vmdk_host* host, uint64_t size_bytes);
img_status vmdk_host_flush(const vmdk_host* host);
void vmdk_host_close(vmdk_host* host);
int vmdk_host_remove_file(const char* path);
/* Atomically replaces target_path with source_path (rename/MoveFileExW). */
img_status vmdk_host_replace_file(
    const char* source_path,
    const char* target_path);

#ifdef __cplusplus
}
#endif

#endif
