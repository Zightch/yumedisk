#include "private.h"

typedef struct loader_instance_context {
    img_instance inner;
    mkfs_module_handle* module;
} loader_instance_context;

static img_status loader_instance_image_state(
    img_instance* instance,
    img_image_state* out_state)
{
    loader_instance_context* context = (loader_instance_context*)instance->context;

    return img_instance_image_state(&context->inner, out_state);
}

static img_status loader_instance_resize(
    img_instance* instance,
    uint64_t size_bytes)
{
    loader_instance_context* context = (loader_instance_context*)instance->context;
    img_status status;

    status = img_instance_resize(&context->inner, size_bytes);
    if (status == IMG_STATUS_OK) {
        /* A provider may replace io.context or callbacks during resize, not
         * only capacity; refresh the entire embedded ByteIO descriptor. */
        instance->io = context->inner.io;
    }
    return status;
}

static void loader_instance_close(img_instance* instance)
{
    loader_instance_context* context;

    if (instance == NULL) {
        return;
    }
    context = (loader_instance_context*)instance->context;
    if (context != NULL) {
        img_instance_close(&context->inner);
        mkfs_module_unload(context->module);
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(instance, 0, sizeof(*instance));
}

img_status loader_open_with_plugin(
    mkfs_plugin_module* plugin,
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_instance* out_instance,
    img_open_result* out_result,
    char* error,
    size_t error_size)
{
    img_open_request request;
    img_open_result result;
    img_instance inner_instance;
    loader_instance_context* context;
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
    memset(&inner_instance, 0, sizeof(inner_instance));

    status = plugin->desc->open(&request, &inner_instance, &result);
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
        if (inner_instance.close != NULL) {
            img_instance_close(&inner_instance);
        } else {
            memset(&inner_instance, 0, sizeof(inner_instance));
        }
        return status;
    }
    if (!img_instance_is_complete(&inner_instance)) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s returned an incomplete img_instance for %s",
            plugin->name,
            path);
        loader_set_error(error, error_size, message);
        if (inner_instance.close != NULL) {
            img_instance_close(&inner_instance);
        } else {
            memset(&inner_instance, 0, sizeof(inner_instance));
        }
        return IMG_STATUS_PLUGIN_LOAD_FAILED;
    }

    context = (loader_instance_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        img_instance_close(&inner_instance);
        return IMG_STATUS_NO_MEMORY;
    }
    context->inner = inner_instance;
    context->module = plugin->module;

    memset(out_instance, 0, sizeof(*out_instance));
    out_instance->context = context;
    /* Expose the provider ByteIO directly; the loader keeps only module
     * lifetime and management wrappers. */
    out_instance->io = inner_instance.io;
    out_instance->resize = loader_instance_resize;
    out_instance->image_state = loader_instance_image_state;
    out_instance->close = loader_instance_close;
    return IMG_STATUS_OK;
}
