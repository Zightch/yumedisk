#include "../common/file_ops.h"
#include "../common/plugin_byteio.h"
#include <img/img_plugin.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct raw_io_context {
    FILE* stream;
    int read_only;
    img_plugin_lock lock;
} raw_io_context;

static byteio_status raw_read_at(
    raw_io_context* context, uint64_t offset, void* data, uint64_t length)
{
    uint8_t* output = (uint8_t*)data;
    uint64_t remaining = length;

    if (mkfs_file_seek(context->stream, offset, SEEK_SET) != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    while (remaining > 0U) {
        size_t chunk = (remaining > 65536U) ? 65536U : (size_t)remaining;

        if (fread(output, 1U, chunk, context->stream) != chunk) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        output += chunk;
        remaining -= (uint64_t)chunk;
    }
    return BYTEIO_STATUS_OK;
}

static byteio_status raw_write_at(
    raw_io_context* context, uint64_t offset, const void* data, uint64_t length)
{
    const uint8_t* input = (const uint8_t*)data;
    uint64_t remaining = length;

    if (context->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if (mkfs_file_seek(context->stream, offset, SEEK_SET) != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    while (remaining > 0U) {
        size_t chunk = (remaining > 65536U) ? 65536U : (size_t)remaining;

        if (fwrite(input, 1U, chunk, context->stream) != chunk) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        input += chunk;
        remaining -= (uint64_t)chunk;
    }
    return BYTEIO_STATUS_OK;
}

static byteio_status raw_fill_range(
    raw_io_context* context, uint64_t offset, uint64_t length, uint8_t value)
{
    uint8_t buffer[65536];
    uint64_t remaining = length;

    if (context->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if (mkfs_file_seek(context->stream, offset, SEEK_SET) != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    memset(buffer, (int)value, sizeof(buffer));
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(buffer))
            ? sizeof(buffer)
            : (size_t)remaining;

        if (fwrite(buffer, 1U, chunk, context->stream) != chunk) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        remaining -= (uint64_t)chunk;
    }
    return BYTEIO_STATUS_OK;
}

static byteio_status raw_flush_context(raw_io_context* context)
{
    if (context->read_only != 0) {
        return (fflush(context->stream) == 0)
            ? BYTEIO_STATUS_OK
            : BYTEIO_STATUS_IO_ERROR;
    }
    if (mkfs_file_sync(context->stream) != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    return BYTEIO_STATUS_OK;
}

IMG_DEFINE_BYTEIO(
    raw_io_context, 1, ctx->stream != NULL,
    raw_read_at, raw_write_at, raw_fill_range, raw_flush_context)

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

static img_status raw_instance_resize(img_instance* instance, uint64_t size_bytes)
{
    raw_io_context* context;
    img_status status;

    if ((instance == NULL) || (instance->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (raw_io_context*)instance->context;
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (context->stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = raw_resize_to(context, instance->io.size_bytes, size_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    instance->io.size_bytes = size_bytes;
    return IMG_STATUS_OK;
}

static void raw_instance_close(img_instance* instance)
{
    raw_io_context* context;

    if (instance == NULL) {
        return;
    }
    context = (raw_io_context*)instance->context;
    if (context != NULL) {
        img_plugin_lock_destroy(&context->lock);
        if (context->stream != NULL) {
            (void)fclose(context->stream);
            context->stream = NULL;
        }
        free(context);
    }
    memset(instance, 0, sizeof(*instance));
}

static img_status raw_instance_image_state(img_instance* instance, img_image_state* out_state)
{
    (void)instance;
    if (out_state == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

static img_status raw_plugin_open(
    const img_open_request* request,
    img_instance* out_instance,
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
    if ((request == NULL) || (out_instance == NULL) ||
        (request->path == NULL) || (request->path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_instance, 0, sizeof(*out_instance));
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

    img_plugin_lock_init(&context->lock);
    img_bind_byteio(out_instance, context, size_bytes);
    out_instance->resize = raw_instance_resize;
    out_instance->image_state = raw_instance_image_state;
    out_instance->close = raw_instance_close;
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
