#include "partition.h"

#include <stdlib.h>
#include <string.h>

typedef struct mkfs_partition_view_context {
    img_io* backend_io;
    uint64_t base_offset;
    uint64_t size_bytes;
} mkfs_partition_view_context;

static mkfs_status partition_view_read_at(img_io* io, uint64_t offset, void* data, size_t length) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)io->context;
    return img_io_read_at(context->backend_io, context->base_offset + offset, data, length);
}

static mkfs_status partition_view_write_at(img_io* io, uint64_t offset, const void* data, size_t length) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)io->context;
    return img_io_write_at(context->backend_io, context->base_offset + offset, data, length);
}

static mkfs_status partition_view_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)io->context;
    return img_io_fill_range(context->backend_io, context->base_offset + offset, length, value);
}

static mkfs_status partition_view_resize(img_io* io, uint64_t size_bytes) {
    (void)io;
    (void)size_bytes;
    return IMG_STATUS_UNSUPPORTED;
}

static mkfs_status partition_view_flush(img_io* io) {
    mkfs_partition_view_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_partition_view_context*)io->context;
    return img_io_flush(context->backend_io);
}

static void partition_view_close(img_io* io) {
    mkfs_partition_view_context* context;

    if (io == NULL) {
        return;
    }
    if (io->context != NULL) {
        context = (mkfs_partition_view_context*)io->context;
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

mkfs_status mkfs_partition_open_volume(img_io* backend_io, const mkfs_layout* layout, img_io* volume_io) {
    mkfs_partition_view_context* context;

    if ((backend_io == NULL) || (layout == NULL) || (volume_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((layout->partition_offset_bytes + layout->partition_size_bytes) > backend_io->size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_partition_view_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    context->backend_io = backend_io;
    context->base_offset = layout->partition_offset_bytes;
    context->size_bytes = layout->partition_size_bytes;

    memset(volume_io, 0, sizeof(*volume_io));
    volume_io->context = context;
    volume_io->size_bytes = layout->partition_size_bytes;
    volume_io->read_at = partition_view_read_at;
    volume_io->write_at = partition_view_write_at;
    volume_io->fill_range = partition_view_fill_range;
    volume_io->resize = partition_view_resize;
    volume_io->flush = partition_view_flush;
    volume_io->close = partition_view_close;
    return IMG_STATUS_OK;
}
