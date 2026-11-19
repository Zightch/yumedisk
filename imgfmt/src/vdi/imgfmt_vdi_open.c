#include "imgfmt_vdi_internal.h"
#include "imgfmt_vdi_open.h"

#include <stdlib.h>
#include <string.h>





img_status imgfmt_vdi_open_with_options(
    img_io* host_io,
    const imgfmt_vdi_file_options* options,
    img_file* vdi_file)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    if ((host_io == NULL) || (vdi_file == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((host_io->read_at == NULL) ||
        (host_io->write_at == NULL) ||
        (host_io->fill_range == NULL) ||
        (host_io->resize == NULL) ||
        (host_io->flush == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (imgfmt_vdi_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    context->host_io = host_io;

    if (host_io->size_bytes == 0U) {
        if ((options == NULL) || !options->has_create_disk_size) {
            free(context);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = imgfmt_vdi_initialize_layout(context, options);
        if (status != IMG_STATUS_OK) {
            free(context->allocated_entries);
            free(context->block_map);
            free(context);
            return status;
        }
    } else {
        status = imgfmt_vdi_load_header(host_io, context);
        if (status != IMG_STATUS_OK) {
            free(context);
            return status;
        }
        status = imgfmt_vdi_load_block_map(host_io, context);
        if (status != IMG_STATUS_OK) {
            free(context->allocated_entries);
            free(context->block_map);
            free(context);
            return status;
        }
    }

    memset(vdi_file, 0, sizeof(*vdi_file));
    vdi_file->context = context;
    vdi_file->size_bytes = context->header.disk_size;
    vdi_file->read_at = vdi_file_read_at;
    vdi_file->write_at = vdi_file_write_at;
    vdi_file->fill_range = vdi_file_fill_range;
    vdi_file->flush = vdi_file_flush;
    vdi_file->close = vdi_file_close;
    return IMG_STATUS_OK;
}
