#include "raw.h"

#include <stdlib.h>
#include <string.h>

typedef struct mkfs_raw_file_context {
    mkfs_io* host_io;
} mkfs_raw_file_context;

static mkfs_status raw_file_read_at(mkfs_io* io, uint64_t offset, void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_raw_file_context*)io->context;
    return mkfs_io_read_at(context->host_io, offset, data, length);
}

static mkfs_status raw_file_write_at(mkfs_io* io, uint64_t offset, const void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_raw_file_context*)io->context;
    return mkfs_io_write_at(context->host_io, offset, data, length);
}

static mkfs_status raw_file_byte_range(mkfs_io* io, uint64_t offset, uint64_t length, uint8_t num) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_raw_file_context*)io->context;
    return mkfs_io_byte_range(context->host_io, offset, length, num);
}

static mkfs_status raw_file_flush(mkfs_io* io) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)io->context;
    return mkfs_io_flush(context->host_io);
}

static void raw_file_close(mkfs_io* io) {
    mkfs_raw_file_context* context;

    if (io == NULL) {
        return;
    }
    if (io->context != NULL) {
        context = (mkfs_raw_file_context*)io->context;
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

mkfs_status mkfs_raw_file_open(mkfs_io* host_io, mkfs_io* raw_file_io) {
    mkfs_raw_file_context* context;

    if ((host_io == NULL) || (raw_file_io == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((host_io->size_bytes == 0U) || (host_io->read_at == NULL) || (host_io->write_at == NULL) || (host_io->byte_range == NULL) || (host_io->flush == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }
    context->host_io = host_io;

    memset(raw_file_io, 0, sizeof(*raw_file_io));
    raw_file_io->context = context;
    raw_file_io->size_bytes = host_io->size_bytes;
    raw_file_io->read_at = raw_file_read_at;
    raw_file_io->write_at = raw_file_write_at;
    raw_file_io->byte_range = raw_file_byte_range;
    raw_file_io->flush = raw_file_flush;
    raw_file_io->close = raw_file_close;
    return MKFS_STATUS_OK;
}
