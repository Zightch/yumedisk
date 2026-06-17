#include "img-format/imgfmt_raw.h"

#include <stdlib.h>
#include <string.h>

typedef struct imgfmt_raw_file_context {
    img_io* host_io;
} imgfmt_raw_file_context;

static img_status raw_file_read_at(img_file* file, uint64_t offset, void* data, size_t length)
{
    imgfmt_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (imgfmt_raw_file_context*)file->context;
    return img_io_read_at(context->host_io, offset, data, length);
}

static img_status raw_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length)
{
    imgfmt_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (imgfmt_raw_file_context*)file->context;
    return img_io_write_at(context->host_io, offset, data, length);
}

static img_status raw_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value)
{
    imgfmt_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (imgfmt_raw_file_context*)file->context;
    return img_io_fill_range(context->host_io, offset, length, value);
}

static img_status raw_file_flush(img_file* file)
{
    imgfmt_raw_file_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (imgfmt_raw_file_context*)file->context;
    return img_io_flush(context->host_io);
}

static void raw_file_close(img_file* file)
{
    imgfmt_raw_file_context* context;

    if (file == NULL) {
        return;
    }
    if (file->context != NULL) {
        context = (imgfmt_raw_file_context*)file->context;
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(file, 0, sizeof(*file));
}

img_status imgfmt_raw_file_open(img_io* host_io, img_file* raw_file)
{
    imgfmt_raw_file_context* context;

    if ((host_io == NULL) || (raw_file == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((host_io->size_bytes == 0U) ||
        (host_io->read_at == NULL) ||
        (host_io->write_at == NULL) ||
        (host_io->fill_range == NULL) ||
        (host_io->flush == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (imgfmt_raw_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return IMG_STATUS_NO_MEMORY;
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
    return IMG_STATUS_OK;
}
