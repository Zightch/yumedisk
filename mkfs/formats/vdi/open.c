#include "internal.h"
#include "../common/plugin_byteio.h"

#include "../common/file_ops.h"
#include <img/img_plugin.h>

#include <stdlib.h>
#include <string.h>

static img_status vdi_context_resolve_parent(
    vdi_file_context* context,
    const char* path,
    const vdi_ancestor* ancestors)
{
    char* parent_path = NULL;
    vdi_file_context* parent = NULL;
    vdi_ancestor current;
    img_status status;

    if (context->header.image_type != VDI_IMAGE_TYPE_DIFF) {
        return IMG_STATUS_OK;
    }
    status = vdi_find_parent_path(path, &context->header, &parent_path);
    if (status == IMG_STATUS_OK) {
        current.uuid_create = context->header.uuid_create;
        current.previous = ancestors;
        if (vdi_ancestor_contains_uuid(&current, context->header.uuid_linkage)) {
            status = IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_open_existing_context(
            parent_path,
            1,
            &current,
            &parent);
    }
    free(parent_path);
    if (status == IMG_STATUS_OK) {
        if ((parent->header.disk_size != context->header.disk_size) ||
            (parent->header.block_size != context->header.block_size) ||
            (parent->header.blocks_in_image != context->header.blocks_in_image)) {
            status = IMG_STATUS_LAYOUT_ERROR;
            vdi_context_free(parent);
        } else {
            context->parent = parent;
        }
    }
    return status;
}

static img_status vdi_context_load_existing(
    vdi_file_context* context,
    const char* path,
    const vdi_ancestor* ancestors,
    int apply_recovery,
    int* recovery_needed_out)
{
    int recovery_needed = 0;
    img_status status;

    if (recovery_needed_out != NULL) {
        *recovery_needed_out = 0;
    }
    status = vdi_load_header(&context->host, context);
    if (status == IMG_STATUS_OK) {
        status = vdi_recover_journal(
            &context->host,
            context,
            apply_recovery,
            &recovery_needed);
    }
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((recovery_needed != 0) && (apply_recovery == 0)) {
        if (recovery_needed_out != NULL) {
            *recovery_needed_out = 1;
        }
        return IMG_STATUS_OK;
    }
    /* A replayed journal rewrites the block map and header, so reload what
     * the image now describes. */
    status = vdi_load_header(&context->host, context);
    if (status == IMG_STATUS_OK) {
        if (context->header.image_type == VDI_IMAGE_TYPE_FIXED) {
            status = vdi_load_block_map_raw(&context->host, context);
        } else {
            status = vdi_load_block_map(&context->host, context);
        }
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_context_resolve_parent(context, path, ancestors);
    }
    return status;
}

static void vdi_context_attach_host(
    vdi_file_context* context,
    FILE* stream,
    uint64_t size_bytes,
    int read_only)
{
    img_plugin_lock_init(&context->lock);
    context->magic = VDI_CONTEXT_MAGIC;
    context->host.stream = stream;
    context->host.size_bytes = size_bytes;
    context->host.read_only = read_only;
    context->read_only = read_only;
}

static img_status vdi_context_open_stream(
    FILE* stream,
    uint64_t size_bytes,
    const char* path,
    int read_only,
    const vdi_ancestor* ancestors,
    int apply_recovery,
    int* recovery_needed_out,
    vdi_file_context** out_context)
{
    vdi_file_context* context;
    img_status status;

    if (recovery_needed_out != NULL) {
        *recovery_needed_out = 0;
    }
    if (size_bytes == 0U) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    context = (vdi_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    vdi_context_attach_host(context, stream, size_bytes, read_only);

    status = vdi_context_load_existing(
        context,
        path,
        ancestors,
        apply_recovery,
        recovery_needed_out);
    if (status != IMG_STATUS_OK) {
        vdi_context_free(context);
        return status;
    }
    *out_context = context;
    return IMG_STATUS_OK;
}

img_status vdi_open_existing_context(
    const char* path,
    int read_only,
    const vdi_ancestor* ancestors,
    vdi_file_context** out_context)
{
    FILE* stream;
    uint64_t size_bytes = 0U;
    int recovery_needed = 0;
    img_status status;

    if ((path == NULL) || (path[0] == '\0') || (out_context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_context = NULL;
    status = mkfs_open_existing(path, read_only, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (mkfs_file_size(stream, &size_bytes) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    status = vdi_context_open_stream(
        stream,
        size_bytes,
        path,
        read_only,
        ancestors,
        0,
        &recovery_needed,
        out_context);
    if ((status == IMG_STATUS_OK) && (recovery_needed != 0)) {
        vdi_context_free(*out_context);
        *out_context = NULL;
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return status;
}

typedef struct vdi_creation {
    const vdi_file_options* options;
    vdi_file_context layout;
} vdi_creation;

static img_status prepare_creation(void* user)
{
    vdi_creation* creation = (vdi_creation*)user;
    return vdi_prepare_layout(&creation->layout, creation->options);
}

static img_status vdi_io_image_state(img_instance* instance, img_image_state* out_state)
{
    (void)instance;
    if (out_state == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

IMG_DEFINE_BYTEIO(
    vdi_file_context, ctx->magic == VDI_CONTEXT_MAGIC, ctx->recovery_required == 0,
    vdi_context_read_at, vdi_context_write_at, vdi_context_fill_range, vdi_context_flush)

img_status vdi_open_with_options_result(
    const char* path,
    uint32_t open_flags,
    const vdi_file_options* options,
    img_instance* out_io,
    img_open_result* out_result)
{
    vdi_file_context* context = NULL;
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    vdi_creation creation = {0};
    int read_only;
    int create_new;
    int apply_repair;
    img_status status;

    if (out_result != NULL) {
        out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    }
    if ((path == NULL) || (path[0] == '\0') || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));
    read_only = (open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;
    apply_repair = ((open_flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U) &&
                   (read_only == 0);
    creation.options = options;
    status = mkfs_open_image(
        path, open_flags, prepare_creation, &creation, &stream, &size_bytes, &create_new);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (create_new != 0) {
        context = (vdi_file_context*)calloc(1U, sizeof(*context));
        if (context == NULL) {
            (void)fclose(stream);
            return IMG_STATUS_NO_MEMORY;
        }
        *context = creation.layout;
        vdi_context_attach_host(context, stream, size_bytes, read_only);
        status = vdi_write_initial_layout(context);
        if ((status == IMG_STATUS_OK) &&
            (context->header.image_type == VDI_IMAGE_TYPE_DIFF)) {
            status = vdi_context_resolve_parent(context, path, NULL);
            if ((status == IMG_STATUS_NOT_FOUND) &&
                (vdi_create_has_parent_path(options) == 0)) {
                /* A diff created from explicit UUIDs may be moved next to its
                 * parent later; opening it without the parent still reports
                 * NOT_FOUND. */
                status = IMG_STATUS_OK;
            }
        }
        if (status != IMG_STATUS_OK) {
            vdi_context_free(context);
            return status;
        }
    } else {
        int recovery_needed = 0;
        uint32_t repair_needed_flags = 0U;
        int repaired_or_read_only_unavailable;

        status = vdi_context_open_stream(
            stream,
            size_bytes,
            path,
            read_only,
            NULL,
            apply_repair ? 1 : 0,
            &recovery_needed,
            &context);
        if (status != IMG_STATUS_OK) {
            if (out_result != NULL) {
                if (status == IMG_STATUS_LAYOUT_ERROR) {
                    out_result->image_state = IMG_IMAGE_STATE_UNREPAIRABLE;
                }
            }
            return status;
        }
        repaired_or_read_only_unavailable =
            ((open_flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U) && (read_only != 0);
        if (recovery_needed != 0) {
            vdi_context_free(context);
            context = NULL;
            if (out_result != NULL) {
                out_result->image_state = IMG_IMAGE_STATE_REPAIRABLE;
            }
            return repaired_or_read_only_unavailable
                ? IMG_STATUS_UNSUPPORTED
                : IMG_STATUS_LAYOUT_ERROR;
        }
        status = vdi_context_check_repair(
            context,
            VDI_REPAIR_ALL_SAFE,
            apply_repair ? 1 : 0,
            &repair_needed_flags,
            NULL);
        if (status != IMG_STATUS_OK) {
            vdi_context_free(context);
            if (out_result != NULL) {
                if (status == IMG_STATUS_LAYOUT_ERROR) {
                    out_result->image_state = IMG_IMAGE_STATE_UNREPAIRABLE;
                }
            }
            return status;
        }
        if ((repair_needed_flags != 0U) && (apply_repair == 0)) {
            vdi_context_free(context);
            if (out_result != NULL) {
                out_result->image_state = IMG_IMAGE_STATE_REPAIRABLE;
            }
            return repaired_or_read_only_unavailable
                ? IMG_STATUS_UNSUPPORTED
                : IMG_STATUS_LAYOUT_ERROR;
        }
    }

    img_bind_byteio(out_io, context, context->header.disk_size);
    out_io->resize = vdi_io_resize;
    out_io->image_state = vdi_io_image_state;
    out_io->close = vdi_io_close;
    if (out_result != NULL) {
        out_result->image_state = IMG_IMAGE_STATE_CLEAN;
    }
    return IMG_STATUS_OK;
}

img_status vdi_open_with_options(
    const char* path,
    uint32_t open_flags,
    const vdi_file_options* options,
    img_instance* out_io)
{
    img_open_result result;

    result.struct_size = (uint32_t)sizeof(result);
    result.image_state = IMG_IMAGE_STATE_UNKNOWN;
    return vdi_open_with_options_result(
        path,
        open_flags,
        options,
        out_io,
        &result);
}

static img_status vdi_plugin_open(
    const img_open_request* request,
    img_instance* out_io,
    img_open_result* out_result)
{
    vdi_file_options options;

    if ((out_result == NULL) || (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if ((request == NULL) || (out_io == NULL) ||
        (request->path == NULL) || (request->path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((request->sector_size != 0U) && (request->sector_size != VDI_SECTOR_SIZE)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    memset(&options, 0, sizeof(options));
    if (request->create_size_bytes != 0U) {
        options.has_create_disk_size = 1;
        options.create_disk_size_bytes = request->create_size_bytes;
    }
    return vdi_open_with_options_result(
        request->path,
        request->open_flags,
        &options,
        out_io,
        out_result);
}

static const char* const VDI_EXTENSIONS[] = { ".vdi" };

static const img_plugin_desc VDI_PLUGIN_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    VDI_EXTENSIONS,
    1U,
    0U,
    vdi_plugin_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &VDI_PLUGIN_DESC;
}
