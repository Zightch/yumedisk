#include "internal.h"

#include "../common/file_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static img_status vmdk_resize_read_descriptor_file(
    const char* path,
    unsigned char** out_data,
    size_t* out_length)
{
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    unsigned char* data;
    img_status status;

    *out_data = NULL;
    *out_length = 0U;
    status = mkfs_open_existing(path, 1, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (mkfs_file_size(stream, &size_bytes) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    if ((size_bytes == 0U) || (size_bytes > VMDK_DESCRIPTOR_MAX_BYTES) ||
        (size_bytes > (uint64_t)SIZE_MAX)) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    data = (unsigned char*)malloc((size_t)size_bytes);
    if (data == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    if ((mkfs_file_seek(stream, 0U, SEEK_SET) != 0) ||
        (fread(data, 1U, (size_t)size_bytes, stream) != (size_t)size_bytes)) {
        free(data);
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    (void)fclose(stream);
    *out_data = data;
    *out_length = (size_t)size_bytes;
    return IMG_STATUS_OK;
}

static img_status vmdk_resize_write_file_atomic(
    const char* path,
    const unsigned char* data,
    size_t length)
{
    char temp_path[VMDK_PATH_MAX];
    FILE* stream = NULL;
    img_status status;

    status = vmdk_temp_file_create(
        path,
        "resize",
        temp_path,
        sizeof(temp_path),
        &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((length > 0U) &&
        (fwrite(data, 1U, length, stream) != length)) {
        (void)fclose(stream);
        (void)vmdk_host_remove_file(temp_path);
        return IMG_STATUS_IO_ERROR;
    }
    if (mkfs_file_sync(stream) != 0) {
        (void)fclose(stream);
        (void)vmdk_host_remove_file(temp_path);
        return IMG_STATUS_IO_ERROR;
    }
    if (fclose(stream) != 0) {
        (void)vmdk_host_remove_file(temp_path);
        return IMG_STATUS_IO_ERROR;
    }
    status = vmdk_host_replace_file(temp_path, path);
    if (status != IMG_STATUS_OK) {
        (void)vmdk_host_remove_file(temp_path);
        return status;
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_resize_single_flat(
    vmdk_disk* disk,
    uint64_t new_size_bytes)
{
    vmdk_extent* extent;
    uint64_t new_sectors = new_size_bytes / (uint64_t)VMDK_SECTOR_SIZE;
    uint64_t old_host_size;
    uint64_t target_host_size;
    unsigned char* old_raw = NULL;
    size_t old_length = 0U;
    unsigned char* new_raw = NULL;
    size_t new_capacity;
    size_t new_length = 0U;
    img_status status;

    if (new_sectors == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    extent = &disk->extents[0];
    if (extent->flat_offset_bytes > (UINT64_MAX - new_size_bytes)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    old_host_size = extent->host.size_bytes;
    target_host_size = extent->flat_offset_bytes + new_size_bytes;
    status = vmdk_resize_read_descriptor_file(
        disk->path,
        &old_raw,
        &old_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (old_length > (SIZE_MAX - 32U)) {
        free(old_raw);
        return IMG_STATUS_NO_MEMORY;
    }
    new_capacity = old_length + 32U;
    new_raw = (unsigned char*)malloc(new_capacity);
    if (new_raw == NULL) {
        free(old_raw);
        return IMG_STATUS_NO_MEMORY;
    }
    status = vmdk_descriptor_patch_extent_size(
        old_raw,
        old_length,
        new_sectors,
        new_raw,
        new_capacity,
        &new_length);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }

    if (new_size_bytes > disk->size_bytes) {
        /* Grow: extend the flat extent and flush before publishing the new
         * descriptor capacity.  A failed descriptor update truncates the
         * extension back so the old logical image stays intact. */
        status = vmdk_host_resize(&extent->host, target_host_size);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        status = vmdk_host_flush(&extent->host);
        if (status != IMG_STATUS_OK) {
            (void)vmdk_host_resize(&extent->host, old_host_size);
            goto cleanup;
        }
        status = vmdk_resize_write_file_atomic(
            disk->path,
            new_raw,
            new_length);
        if (status != IMG_STATUS_OK) {
            (void)vmdk_host_resize(&extent->host, old_host_size);
            goto cleanup;
        }
    } else {
        /* Shrink: publish the smaller descriptor first, then truncate the
         * flat extent; if truncation fails restore the original descriptor. */
        status = vmdk_resize_write_file_atomic(
            disk->path,
            new_raw,
            new_length);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        status = vmdk_host_resize(&extent->host, target_host_size);
        if (status != IMG_STATUS_OK) {
            (void)vmdk_resize_write_file_atomic(
                disk->path,
                old_raw,
                old_length);
            goto cleanup;
        }
        status = vmdk_host_flush(&extent->host);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }

    extent->size_sectors = new_sectors;
    extent->host.size_bytes = target_host_size;
    disk->capacity_sectors = new_sectors;
    disk->descriptor.extents[0].size_sectors = new_sectors;
    disk->size_bytes = new_size_bytes;
    status = IMG_STATUS_OK;

cleanup:
    free(old_raw);
    free(new_raw);
    return status;
}

img_status vmdk_disk_resize(vmdk_disk* disk, uint64_t size_bytes)
{
    if (disk == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (disk->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (disk->write_broken != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if ((size_bytes == 0U) ||
        ((size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (size_bytes == disk->size_bytes) {
        return IMG_STATUS_OK;
    }
    if (disk->parent != NULL) {
        /* The parent chain is read-only and must keep the same capacity. */
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((disk->extent_count == 0U) || (disk->extents == NULL)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (disk->descriptor_embedded != 0) {
        if ((disk->extent_count == 1U) &&
            (disk->extents[0].is_sparse != 0) &&
            (vmdk_text_equals_ascii_ci(
                 disk->descriptor.create_type,
                 "monolithicSparse") != 0)) {
            return vmdk_monolithic_rebuild(
                disk,
                size_bytes / (uint64_t)VMDK_SECTOR_SIZE,
                1,
                NULL);
        }
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((disk->extent_count == 1U) &&
        (disk->extents[0].is_sparse == 0) &&
        (vmdk_text_equals_ascii_ci(
             disk->descriptor.create_type,
             "monolithicFlat") != 0)) {
        return vmdk_resize_single_flat(disk, size_bytes);
    }
    return IMG_STATUS_UNSUPPORTED;
}
