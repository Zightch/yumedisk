#include "../common/file_ops.h"
#include <img/img_plugin.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct raw_io_context {
    FILE* stream;
    int read_only;
} raw_io_context;


static img_status raw_io_read_at(img_io* io, uint64_t offset, void* data, size_t length)
{
    raw_io_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    context = (raw_io_context*)io->context;
    if (context->stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (mkfs_file_seek(context->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, context->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status raw_io_write_at(img_io* io, uint64_t offset, const void* data, size_t length)
{
    raw_io_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    context = (raw_io_context*)io->context;
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (context->stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (mkfs_file_seek(context->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, context->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status raw_io_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value)
{
    raw_io_context* context;
    uint8_t buffer[65536];
    uint64_t remaining;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    context = (raw_io_context*)io->context;
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (context->stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (mkfs_file_seek(context->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    memset(buffer, (int)value, sizeof(buffer));
    remaining = length;
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(buffer))
            ? sizeof(buffer)
            : (size_t)remaining;

        if (fwrite(buffer, 1U, chunk, context->stream) != chunk) {
            return IMG_STATUS_IO_ERROR;
        }
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

static img_status raw_resize_to(raw_io_context* context, uint64_t old_size, uint64_t target_size)
{
    static const uint8_t zero = 0U;

    if (target_size == old_size) {
        return IMG_STATUS_OK;
    }
    if (target_size < old_size) {
        if (mkfs_file_truncate(context->stream, target_size) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
        return IMG_STATUS_OK;
    }

    /* Extend with a final byte write; the filesystem supplies zeroes for the
     * gap, so large RAW images do not require writing every new byte. */
    if (mkfs_file_seek(context->stream, target_size - 1U, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fwrite(&zero, 1U, 1U, context->stream) != 1U) {
        (void)mkfs_file_truncate(context->stream, old_size);
        return IMG_STATUS_IO_ERROR;
    }
    if (fflush(context->stream) != 0) {
        (void)mkfs_file_truncate(context->stream, old_size);
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status raw_io_resize(img_io* io, uint64_t size_bytes)
{
    raw_io_context* context;
    img_status status;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (raw_io_context*)io->context;
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (context->stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = raw_resize_to(context, io->size_bytes, size_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    io->size_bytes = size_bytes;
    return IMG_STATUS_OK;
}

static img_status raw_io_flush(img_io* io)
{
    raw_io_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (raw_io_context*)io->context;
    if (context->stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->read_only != 0) {
        return (fflush(context->stream) == 0) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
    }
    if (mkfs_file_sync(context->stream) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static void raw_io_close(img_io* io)
{
    raw_io_context* context;

    if (io == NULL) {
        return;
    }
    context = (raw_io_context*)io->context;
    if (context != NULL) {
        if (context->stream != NULL) {
            (void)fclose(context->stream);
            context->stream = NULL;
        }
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

static img_status raw_plugin_open(
    const img_open_request* request,
    img_io* out_io,
    img_open_result* out_result)
{
    raw_io_context* context;
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    int read_only;
    int create_new;
    img_status status;

    if ((out_result == NULL) || (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if ((request == NULL) || (out_io == NULL) ||
        (request->path == NULL) || (request->path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));
    read_only = (request->open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;
    status = mkfs_open_image(
        request->path, request->open_flags, NULL, NULL, &stream, &size_bytes, &create_new);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    context = (raw_io_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    context->stream = stream;
    context->read_only = read_only;

    if (create_new && (request->create_size_bytes != 0U)) {
        status = raw_resize_to(context, 0U, request->create_size_bytes);
        if (status != IMG_STATUS_OK) {
            (void)fclose(stream);
            free(context);
            return status;
        }
        size_bytes = request->create_size_bytes;
    }

    out_io->context = context;
    out_io->size_bytes = size_bytes;
    out_io->read_at = raw_io_read_at;
    out_io->write_at = raw_io_write_at;
    out_io->fill_range = raw_io_fill_range;
    out_io->resize = raw_io_resize;
    out_io->flush = raw_io_flush;
    out_io->close = raw_io_close;
    out_result->image_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

static const char* const RAW_EXTENSIONS[] = { ".img", ".raw" };

static const img_plugin_desc RAW_PLUGIN_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    RAW_EXTENSIONS,
    2U,
    0U,
    raw_plugin_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &RAW_PLUGIN_DESC;
}
