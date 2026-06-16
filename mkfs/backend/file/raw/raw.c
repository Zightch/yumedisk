#include "raw.h"

#include <stdlib.h>
#include <string.h>

typedef struct mkfs_raw_file_context {
    mkfs_backend_io* host_io;
} mkfs_raw_file_context;

static mkfs_status raw_file_read_at(mkfs_file* file, uint64_t offset, void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)file->context;
    return mkfs_backend_io_read_at(context->host_io, offset, data, length);
}

static mkfs_status raw_file_write_at(mkfs_file* file, uint64_t offset, const void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)file->context;
    return mkfs_backend_io_write_at(context->host_io, offset, data, length);
}

static mkfs_status raw_file_fill_range(mkfs_file* file, uint64_t offset, uint64_t length, uint8_t value) {
    mkfs_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)file->context;
    return mkfs_backend_io_fill_range(context->host_io, offset, length, value);
}

static mkfs_status raw_file_flush(mkfs_file* file) {
    mkfs_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)file->context;
    return mkfs_backend_io_flush(context->host_io);
}

static void raw_file_close(mkfs_file* file) {
    mkfs_raw_file_context* context;

    if (file == NULL) {
        return;
    }
    if (file->context != NULL) {
        context = (mkfs_raw_file_context*)file->context;
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(file, 0, sizeof(*file));
}

mkfs_status mkfs_raw_file_open(mkfs_backend_io* host_io, mkfs_file* raw_file) {
    mkfs_raw_file_context* context;

    if ((host_io == NULL) || (raw_file == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((host_io->size_bytes == 0U) || (host_io->read_at == NULL) || (host_io->write_at == NULL) || (host_io->fill_range == NULL) || (host_io->flush == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }
    context->host_io = host_io;

    memset(raw_file, 0, sizeof(*raw_file));
    raw_file->context = context;
    raw_file->size_bytes = host_io->size_bytes;
    raw_file->read_at = raw_file_read_at;
    raw_file->write_at = raw_file_write_at;
    raw_file->fill_range = raw_file_fill_range;
    raw_file->flush = raw_file_flush;
    raw_file->close = raw_file_close;
    return MKFS_STATUS_OK;
}
