#include "private.h"

typedef struct loader_io_context {
    img_io inner;
    mkfs_module_handle* module;
} loader_io_context;

static img_status loader_io_read_at(img_io* io, uint64_t offset, void* data, size_t length)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_read_at(&context->inner, offset, data, length);
}

static img_status loader_io_write_at(img_io* io, uint64_t offset, const void* data, size_t length)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_write_at(&context->inner, offset, data, length);
}

static img_status loader_io_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_fill_range(&context->inner, offset, length, value);
}

static img_status loader_io_resize(img_io* io, uint64_t size_bytes)
{
    loader_io_context* context = (loader_io_context*)io->context;
    img_status status;

    status = img_io_resize(&context->inner, size_bytes);
    if (status == IMG_STATUS_OK) {
        io->size_bytes = context->inner.size_bytes;
    }
    return status;
}

static img_status loader_io_flush(img_io* io)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_flush(&context->inner);
}

static void loader_io_close(img_io* io)
{
    loader_io_context* context;

    if (io == NULL) {
        return;
    }
    context = (loader_io_context*)io->context;
    if (context != NULL) {
        img_io_close(&context->inner);
        mkfs_module_unload(context->module);
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

mkfs_status loader_open_with_plugin(
    mkfs_plugin_module* plugin,
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_io* out_io,
    img_open_result* out_result,
    char* error,
    size_t error_size)
{
    img_open_request request;
    img_open_result result;
    img_io inner_io;
    loader_io_context* context;
    img_status status;
    char message[1024];

    if (out_result != NULL) {
        out_result->struct_size = (uint32_t)sizeof(*out_result);
        out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    }
    memset(&request, 0, sizeof(request));
    request.path = path;
    request.open_flags = open_flags;
    request.sector_size = sector_size;
    request.create_size_bytes = create_size_bytes;
    memset(&result, 0, sizeof(result));
    result.struct_size = (uint32_t)sizeof(result);
    result.image_state = IMG_IMAGE_STATE_UNKNOWN;
    memset(&inner_io, 0, sizeof(inner_io));

    status = plugin->desc->open(&request, &inner_io, &result);
    if (out_result != NULL) {
        out_result->image_state = result.image_state;
    }
    if (status != IMG_STATUS_OK) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s open failed for %s: %s",
            plugin->name,
            path,
            img_status_string(status));
        loader_set_error(error, error_size, message);
        if (inner_io.close != NULL) {
            img_io_close(&inner_io);
        }
        return status;
    }
    if ((inner_io.read_at == NULL) || (inner_io.write_at == NULL) ||
        (inner_io.fill_range == NULL) || (inner_io.resize == NULL) ||
        (inner_io.flush == NULL) || (inner_io.close == NULL)) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s returned an incomplete img_io for %s",
            plugin->name,
            path);
        loader_set_error(error, error_size, message);
        if (inner_io.close != NULL) {
            img_io_close(&inner_io);
        }
        return IMG_STATUS_PLUGIN_LOAD_FAILED;
    }

    context = (loader_io_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        img_io_close(&inner_io);
        return IMG_STATUS_NO_MEMORY;
    }
    context->inner = inner_io;
    context->module = plugin->module;

    memset(out_io, 0, sizeof(*out_io));
    out_io->context = context;
    out_io->size_bytes = inner_io.size_bytes;
    out_io->read_at = loader_io_read_at;
    out_io->write_at = loader_io_write_at;
    out_io->fill_range = loader_io_fill_range;
    out_io->resize = loader_io_resize;
    out_io->flush = loader_io_flush;
    out_io->close = loader_io_close;
    return IMG_STATUS_OK;
}
