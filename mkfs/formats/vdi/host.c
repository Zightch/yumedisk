#include "host.h"

#include "../common/file_ops.h"

#include <string.h>

static img_status vdi_host_check_range(const vdi_host* host, uint64_t offset, uint64_t length)
{
    if (host == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > host->size_bytes) || (length > (host->size_bytes - offset))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vdi_host_read_at(const vdi_host* host, uint64_t offset, void* data, size_t length)
{
    img_status status;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vdi_host_check_range(host, offset, (uint64_t)length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (mkfs_file_seek(host->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, host->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vdi_host_write_at(const vdi_host* host, uint64_t offset, const void* data, size_t length)
{
    img_status status;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vdi_host_check_range(host, offset, (uint64_t)length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (mkfs_file_seek(host->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, host->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vdi_host_fill_range(const vdi_host* host, uint64_t offset, uint64_t length, uint8_t value)
{
    img_status status;
    uint8_t buffer[65536];
    uint64_t remaining;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vdi_host_check_range(host, offset, length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (mkfs_file_seek(host->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    memset(buffer, (int)value, sizeof(buffer));
    remaining = length;
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(buffer))
            ? sizeof(buffer)
            : (size_t)remaining;

        if (fwrite(buffer, 1U, chunk, host->stream) != chunk) {
            return IMG_STATUS_IO_ERROR;
        }
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

img_status vdi_host_range_is_zero(
    const vdi_host* host,
    uint64_t offset,
    uint64_t length,
    int* all_zero)
{
    uint8_t buffer[65536];
    uint64_t current_offset;
    uint64_t remaining;
    img_status status;

    if ((host == NULL) || (all_zero == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vdi_host_check_range(host, offset, length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *all_zero = 1;
    current_offset = offset;
    remaining = length;
    while (remaining > 0U) {
        size_t chunk_size = sizeof(buffer);
        size_t index;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (size_t)remaining;
        }
        status = vdi_host_read_at(host, current_offset, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        for (index = 0U; index < chunk_size; ++index) {
            if (buffer[index] != 0U) {
                *all_zero = 0;
                return IMG_STATUS_OK;
            }
        }
        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }
    return IMG_STATUS_OK;
}

img_status vdi_host_resize(vdi_host* host, uint64_t size_bytes)
{
    uint8_t zero = 0U;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (size_bytes == host->size_bytes) {
        return IMG_STATUS_OK;
    }
    if (size_bytes < host->size_bytes) {
        if (mkfs_file_truncate(host->stream, size_bytes) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
        host->size_bytes = size_bytes;
        return IMG_STATUS_OK;
    }
    if (mkfs_file_seek(host->stream, size_bytes - 1U, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fwrite(&zero, 1U, 1U, host->stream) != 1U) {
        return IMG_STATUS_IO_ERROR;
    }
    host->size_bytes = size_bytes;
    return IMG_STATUS_OK;
}

img_status vdi_host_flush(const vdi_host* host)
{
    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return (fflush(host->stream) == 0) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
    }
    if (mkfs_file_sync(host->stream) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

void vdi_host_close(vdi_host* host)
{
    if (host == NULL) {
        return;
    }
    if (host->stream != NULL) {
        (void)fclose(host->stream);
        host->stream = NULL;
    }
    host->size_bytes = 0U;
    host->read_only = 0;
}
