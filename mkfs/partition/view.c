#include "partition.h"

#include <stdlib.h>
#include <string.h>

typedef struct mkfs_partition_view_context {
    mkfs_file* backend_file;
    uint64_t base_offset;
    uint64_t size_bytes;
} mkfs_partition_view_context;

static mkfs_status partition_view_read_at(mkfs_file* file, uint64_t offset, void* data, size_t length) {
    mkfs_partition_view_context* context;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)file->context;
    return mkfs_file_read_at(context->backend_file, context->base_offset + offset, data, length);
}

static mkfs_status partition_view_write_at(mkfs_file* file, uint64_t offset, const void* data, size_t length) {
    mkfs_partition_view_context* context;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)file->context;
    return mkfs_file_write_at(context->backend_file, context->base_offset + offset, data, length);
}

static mkfs_status partition_view_fill_range(mkfs_file* file, uint64_t offset, uint64_t length, uint8_t value) {
    mkfs_partition_view_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)file->context;
    return mkfs_file_fill_range(context->backend_file, context->base_offset + offset, length, value);
}

static mkfs_status partition_view_flush(mkfs_file* file) {
    mkfs_partition_view_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)file->context;
    return mkfs_file_flush(context->backend_file);
}

static void partition_view_close(mkfs_file* file) {
    mkfs_partition_view_context* context;

    if (file == NULL) {
        return;
    }
    if (file->context != NULL) {
        context = (mkfs_partition_view_context*)file->context;
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(file, 0, sizeof(*file));
}

mkfs_status mkfs_partition_open_volume(mkfs_file* backend_file, const mkfs_layout* layout, mkfs_file* volume_file) {
    mkfs_partition_view_context* context;

    if ((backend_file == NULL) || (layout == NULL) || (volume_file == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((layout->partition_offset_bytes + layout->partition_size_bytes) > backend_file->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_partition_view_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }
    context->backend_file = backend_file;
    context->base_offset = layout->partition_offset_bytes;
    context->size_bytes = layout->partition_size_bytes;

    memset(volume_file, 0, sizeof(*volume_file));
    volume_file->context = context;
    volume_file->size_bytes = layout->partition_size_bytes;
    volume_file->read_at = partition_view_read_at;
    volume_file->write_at = partition_view_write_at;
    volume_file->fill_range = partition_view_fill_range;
    volume_file->flush = partition_view_flush;
    volume_file->close = partition_view_close;
    return MKFS_STATUS_OK;
}
