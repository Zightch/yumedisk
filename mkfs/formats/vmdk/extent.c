#include "internal.h"

#include "../common/file_ops.h"

#include <string.h>

static img_status vmdk_extent_size_bytes(
    const vmdk_extent* extent,
    uint64_t* size_bytes_out)
{
    if ((extent == NULL) || (size_bytes_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((extent->size_sectors == 0U) ||
        (extent->size_sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *size_bytes_out = extent->size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    return IMG_STATUS_OK;
}

img_status vmdk_extent_open_flat(
    vmdk_extent* extent,
    const char* path,
    uint64_t size_sectors,
    uint64_t offset_sectors,
    int read_only)
{
    FILE* stream = NULL;
    uint64_t host_size = 0U;
    uint64_t size_bytes;
    uint64_t offset_bytes;
    img_status status;

    if ((extent == NULL) || (path == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((size_sectors == 0U) ||
        (size_sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE)) ||
        (offset_sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    size_bytes = size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    offset_bytes = offset_sectors * (uint64_t)VMDK_SECTOR_SIZE;

    status = mkfs_open_existing(path, read_only, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (mkfs_file_size(stream, &host_size) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    if ((offset_bytes > host_size) ||
        (size_bytes > (host_size - offset_bytes))) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }

    extent->is_sparse = 0;
    extent->size_sectors = size_sectors;
    extent->flat_offset_bytes = offset_bytes;
    extent->host.stream = stream;
    extent->host.size_bytes = host_size;
    extent->host.read_only = read_only;
    return IMG_STATUS_OK;
}

img_status vmdk_extent_open_sparse(
    vmdk_extent* extent,
    const char* path,
    uint64_t size_sectors,
    int read_only,
    uint32_t metadata_mode)
{
    FILE* stream = NULL;
    uint64_t host_size = 0U;
    unsigned char raw[VMDK_HEADER_SIZE];
    vmdk_sparse_header header;
    img_status status;

    if ((extent == NULL) || (path == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((size_sectors == 0U) ||
        (size_sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = mkfs_open_existing(path, read_only, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (mkfs_file_size(stream, &host_size) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    if ((host_size < (uint64_t)VMDK_HEADER_SIZE) ||
        ((host_size % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }

    extent->is_sparse = 1;
    extent->size_sectors = size_sectors;
    extent->flat_offset_bytes = 0U;
    extent->host.stream = stream;
    extent->host.size_bytes = host_size;
    extent->host.read_only = read_only;
    memset(&extent->sparse, 0, sizeof(extent->sparse));

    status = vmdk_host_read_at(&extent->host, 0U, raw, sizeof(raw));
    if (status != IMG_STATUS_OK) {
        vmdk_extent_release(extent);
        return status;
    }
    vmdk_sparse_decode_header(raw, &header);
    status = vmdk_sparse_validate_header_features(&header);
    if (status == IMG_STATUS_OK) {
        if (header.capacity_sectors != size_sectors) {
            status = IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if (status == IMG_STATUS_OK) {
        if ((header.descriptor_offset_sectors != 0U ||
             header.descriptor_size_sectors != 0U) &&
            ((header.descriptor_offset_sectors < 1U) ||
             (header.descriptor_size_sectors == 0U))) {
            status = IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if (status != IMG_STATUS_OK) {
        vmdk_extent_release(extent);
        return status;
    }
    extent->sparse.header = header;
    status = vmdk_sparse_calculate_layout(
        header.capacity_sectors,
        (uint32_t)header.grain_size_sectors,
        header.num_gtes_per_gt,
        &extent->sparse.layout);
    if (status != IMG_STATUS_OK) {
        vmdk_extent_release(extent);
        return status;
    }
    if (metadata_mode != VMDK_METADATA_MODE_NONE) {
        status = vmdk_sparse_check_repair_metadata(
            &extent->host,
            &extent->sparse.header,
            &extent->sparse.layout,
            (header.descriptor_offset_sectors != 0U ||
             header.descriptor_size_sectors != 0U) ? 1 : 0,
            metadata_mode,
            NULL);
        if (status != IMG_STATUS_OK) {
            vmdk_extent_release(extent);
            return status;
        }
    }
    status = vmdk_sparse_load_metadata(
        &extent->host,
        &extent->sparse,
        host_size / (uint64_t)VMDK_SECTOR_SIZE,
        (header.descriptor_offset_sectors != 0U ||
         header.descriptor_size_sectors != 0U) ? 1 : 0);
    if (status != IMG_STATUS_OK) {
        vmdk_extent_release(extent);
        return status;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_extent_read(
    const vmdk_extent* extent,
    uint64_t offset,
    void* data,
    size_t length)
{
    uint64_t size_bytes;
    img_status status;

    status = vmdk_extent_size_bytes(extent, &size_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((offset > size_bytes) || ((uint64_t)length > (size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (extent->is_sparse != 0) {
        return vmdk_sparse_read(
            &extent->host,
            &extent->sparse,
            offset,
            data,
            length);
    }
    return vmdk_host_read_at(
        &extent->host,
        extent->flat_offset_bytes + offset,
        data,
        length);
}

img_status vmdk_extent_write(
    vmdk_extent* extent,
    uint64_t offset,
    const void* data,
    size_t length)
{
    uint64_t size_bytes;
    img_status status;

    if (extent == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (extent->host.read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vmdk_extent_size_bytes(extent, &size_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((offset > size_bytes) || ((uint64_t)length > (size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (extent->is_sparse != 0) {
        return vmdk_sparse_write(
            &extent->host,
            &extent->sparse,
            offset,
            data,
            length);
    }
    return vmdk_host_write_at(
        &extent->host,
        extent->flat_offset_bytes + offset,
        data,
        length);
}

img_status vmdk_extent_fill(
    vmdk_extent* extent,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    uint64_t size_bytes;
    img_status status;

    if (extent == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (extent->host.read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vmdk_extent_size_bytes(extent, &size_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((offset > size_bytes) || (length > (size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (extent->is_sparse != 0) {
        return vmdk_sparse_fill(
            &extent->host,
            &extent->sparse,
            offset,
            length,
            value);
    }
    return vmdk_host_fill_range(
        &extent->host,
        extent->flat_offset_bytes + offset,
        length,
        value);
}

img_status vmdk_extent_flush(const vmdk_extent* extent)
{
    if (extent == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return vmdk_host_flush(&extent->host);
}

void vmdk_extent_release(vmdk_extent* extent)
{
    if (extent == NULL) {
        return;
    }
    if (extent->is_sparse != 0) {
        vmdk_sparse_extent_release(&extent->sparse);
    }
    vmdk_host_close(&extent->host);
    extent->is_sparse = 0;
    extent->size_sectors = 0U;
    extent->flat_offset_bytes = 0U;
    extent->path[0] = '\0';
}
