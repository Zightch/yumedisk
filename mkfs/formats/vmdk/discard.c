#include "internal.h"

img_status vmdk_file_discard_range(
    img_instance* io,
    uint64_t offset,
    uint64_t length)
{
    vmdk_disk* disk;
    vmdk_extent_cursor cursor;
    vmdk_extent* extent;
    img_status status;
    uint64_t local_offset;
    uint64_t chunk;
    uint64_t extent_start;
    uint32_t index;

    status = vmdk_get_disk(io, &disk);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (disk->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (disk->write_broken != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if ((disk->extent_count == 0U) || (disk->extents == NULL)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    for (index = 0U; index < disk->extent_count; ++index) {
        if (disk->extents[index].is_sparse == 0) {
            return IMG_STATUS_UNSUPPORTED;
        }
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if ((offset > disk->size_bytes) ||
        (length > (disk->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    cursor.disk = disk;
    cursor.offset = offset;
    cursor.remaining = length;
    cursor.index = 0U;
    for (;;) {
        status = vmdk_disk_extent_next(
            &cursor,
            &extent,
            &local_offset,
            &chunk,
            &extent_start);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (extent == NULL) {
            break;
        }
        status = vmdk_sparse_discard_with_parent(
            &extent->host,
            &extent->sparse,
            local_offset,
            chunk,
            extent_start,
            (disk->parent != NULL) ? vmdk_disk_parent_read : NULL,
            disk->parent);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    return vmdk_disk_note_write(disk);
}
