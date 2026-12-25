#include "internal.h"
#include "open.h"

#include "../common/file_ops.h"
#include <img/img_plugin.h>

#include <stdlib.h>
#include <string.h>

static img_status vdi_validate_open_flags(uint32_t flags)
{
    uint32_t known = (uint32_t)(IMG_OPEN_FLAG_OPEN_EXISTING |
                                IMG_OPEN_FLAG_ALLOW_CREATE |
                                IMG_OPEN_FLAG_MUST_CREATE |
                                IMG_OPEN_FLAG_READ_ONLY |
                                IMG_OPEN_FLAG_SAFE_REPAIR);

    if ((flags & ~known) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((flags & (IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_ALLOW_CREATE)) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) &&
        ((flags & IMG_OPEN_FLAG_OPEN_EXISTING) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((flags & IMG_OPEN_FLAG_READ_ONLY) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return IMG_STATUS_OK;
}

static int vdi_file_exists(const char* path)
{
    FILE* stream = mkfs_file_open_utf8(path, "rb");

    if (stream == NULL) {
        return 0;
    }
    (void)fclose(stream);
    return 1;
}

static img_status vdi_resolve_create_size(
    const vdi_file_options* options,
    uint64_t* create_size_bytes)
{
    if ((options == NULL) || (options->has_create_disk_size == 0)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (options->create_disk_size_bytes == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *create_size_bytes = options->create_disk_size_bytes;
    return IMG_STATUS_OK;
}

img_status vdi_open_with_options(
    const char* path,
    uint32_t open_flags,
    const vdi_file_options* options,
    img_io* out_io)
{
    vdi_file_context* context;
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    uint64_t create_size_bytes = 0U;
    int exists;
    int read_only;
    int create_new;
    img_status status;

    if ((path == NULL) || (path[0] == '\0') || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vdi_validate_open_flags(open_flags);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    memset(out_io, 0, sizeof(*out_io));
    read_only = (open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;
    exists = vdi_file_exists(path);

    if ((open_flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) {
        if (exists != 0) {
            return IMG_STATUS_ALREADY_EXISTS;
        }
        create_new = 1;
    } else if ((open_flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) {
        create_new = (exists == 0) ? 1 : 0;
    } else {
        if (exists == 0) {
            return IMG_STATUS_NOT_FOUND;
        }
        create_new = 0;
    }

    if (create_new != 0) {
        if (read_only != 0) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        status = vdi_resolve_create_size(options, &create_size_bytes);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        stream = mkfs_file_open_utf8(path, "wb+");
        if (stream == NULL) {
            return IMG_STATUS_IO_ERROR;
        }
        size_bytes = 0U;
    } else {
        stream = mkfs_file_open_utf8(path, read_only ? "rb" : "r+b");
        if (stream == NULL) {
            return IMG_STATUS_IO_ERROR;
        }
        if (mkfs_file_size(stream, &size_bytes) != 0) {
            (void)fclose(stream);
            return IMG_STATUS_IO_ERROR;
        }
        if (size_bytes == 0U) {
            if (((open_flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) && (read_only == 0)) {
                status = vdi_resolve_create_size(options, &create_size_bytes);
                if (status != IMG_STATUS_OK) {
                    (void)fclose(stream);
                    return status;
                }
                create_new = 1;
            } else {
                (void)fclose(stream);
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
    }

    context = (vdi_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    context->magic = VDI_CONTEXT_MAGIC;
    context->host.stream = stream;
    context->host.size_bytes = size_bytes;
    context->host.read_only = read_only;
    context->read_only = read_only;

    if (create_new != 0) {
        status = vdi_initialize_layout(context, options);
    } else {
        status = vdi_load_header(&context->host, context);
        if (status == IMG_STATUS_OK) {
            status = vdi_recover_journal(&context->host, context);
        }
        if (status == IMG_STATUS_OK) {
            /* A replayed journal rewrites the block map and header, so reload
             * what the image now describes. */
            status = vdi_load_header(&context->host, context);
        }
        if (status == IMG_STATUS_OK) {
            status = vdi_load_block_map(&context->host, context);
        }
    }
    if (status != IMG_STATUS_OK) {
        free(context->allocated_entries);
        free(context->block_map);
        vdi_host_close(&context->host);
        memset(context, 0, sizeof(*context));
        free(context);
        return status;
    }

    out_io->context = context;
    out_io->size_bytes = context->header.disk_size;
    out_io->read_at = vdi_io_read_at;
    out_io->write_at = vdi_io_write_at;
    out_io->fill_range = vdi_io_fill_range;
    out_io->resize = vdi_io_resize;
    out_io->flush = vdi_io_flush;
    out_io->close = vdi_io_close;

    if (((open_flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U) && (read_only == 0)) {
        status = vdi_file_check_and_repair(out_io, VDI_REPAIR_ALL_SAFE, NULL);
        if (status != IMG_STATUS_OK) {
            img_io_close(out_io);
            return status;
        }
    }
    return IMG_STATUS_OK;
}

static img_status vdi_plugin_open(const img_open_request* request, img_io* out_io)
{
    vdi_file_options options;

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
    return vdi_open_with_options(request->path, request->open_flags, &options, out_io);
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
