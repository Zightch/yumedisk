#include "partition.h"

#include <string.h>

typedef struct mkfs_partition_view_context {
    mkfs_io* backend_io;
    uint64_t base_offset;
    uint64_t size_bytes;
} mkfs_partition_view_context;

static mkfs_status partition_view_read_at(mkfs_io* io, uint64_t offset, void* data, size_t length) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_partition_view_context*)io->context;
    return mkfs_io_read_at(context->backend_io, context->base_offset + offset, data, length);
}

static mkfs_status partition_view_write_at(mkfs_io* io, uint64_t offset, const void* data, size_t length) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_partition_view_context*)io->context;
    return mkfs_io_write_at(context->backend_io, context->base_offset + offset, data, length);
}

static mkfs_status partition_view_byte_range(mkfs_io* io, uint64_t offset, uint64_t length, uint8_t num) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_partition_view_context*)io->context;
    return mkfs_io_byte_range(context->backend_io, context->base_offset + offset, length, num);
}

static mkfs_status partition_view_flush(mkfs_io* io) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)io->context;
    return mkfs_io_flush(context->backend_io);
}

static void partition_view_close(mkfs_io* io) {
    if (io == NULL) {
        return;
    }
    if (io->context != NULL) {
        memset(io->context, 0, sizeof(mkfs_partition_view_context));
    }
    memset(io, 0, sizeof(*io));
}

mkfs_status mkfs_partition_open_volume(mkfs_io* backend_io, const mkfs_layout* layout, mkfs_io* volume_io) {
    static mkfs_partition_view_context context;

    if ((backend_io == NULL) || (layout == NULL) || (volume_io == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((layout->partition_offset_bytes + layout->partition_size_bytes) > backend_io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(&context, 0, sizeof(context));
    context.backend_io = backend_io;
    context.base_offset = layout->partition_offset_bytes;
    context.size_bytes = layout->partition_size_bytes;

    memset(volume_io, 0, sizeof(*volume_io));
    volume_io->context = &context;
    volume_io->size_bytes = layout->partition_size_bytes;
    volume_io->read_at = partition_view_read_at;
    volume_io->write_at = partition_view_write_at;
    volume_io->byte_range = partition_view_byte_range;
    volume_io->flush = partition_view_flush;
    volume_io->close = partition_view_close;
    return MKFS_STATUS_OK;
}
