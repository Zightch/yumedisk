#ifndef YUMEDISK_MKFS_FORMATS_VDI_HOST_H
#define YUMEDISK_MKFS_FORMATS_VDI_HOST_H

#ifdef __cplusplus
extern "C" {
#endif

#include <img/img_status.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Plugin-private file object for the host file that carries the VDI image.
 * The plugin owns and closes this stream; it is not a callback interface.
 */
typedef struct vdi_host {
    FILE* stream;
    uint64_t size_bytes;
    int read_only;
} vdi_host;

img_status vdi_host_read_at(const vdi_host* host, uint64_t offset, void* data, size_t length);
img_status vdi_host_write_at(const vdi_host* host, uint64_t offset, const void* data, size_t length);
img_status vdi_host_fill_range(const vdi_host* host, uint64_t offset, uint64_t length, uint8_t value);
img_status vdi_host_range_is_zero(
    const vdi_host* host,
    uint64_t offset,
    uint64_t length,
    int* all_zero);
img_status vdi_host_resize(vdi_host* host, uint64_t size_bytes);
img_status vdi_host_flush(const vdi_host* host);
void vdi_host_close(vdi_host* host);

#ifdef __cplusplus
}
#endif

#endif
