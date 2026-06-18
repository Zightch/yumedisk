#include "vdi.h"

#include <imgfmt/imgfmt_vdi.h>

#include <string.h>

mkfs_status img_vdi_file_open(img_io* host_io, const mkfs_options* options, img_file* vdi_file) {
    imgfmt_vdi_file_options vdi_options;

    if ((host_io == NULL) || (options == NULL) || (vdi_file == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (host_io->size_bytes != 0U) {
        return imgfmt_vdi_file_open(host_io, vdi_file);
    }
    if ((!options->has_new_size) || (options->new_size_mib == 0U)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(&vdi_options, 0, sizeof(vdi_options));
    vdi_options.has_create_disk_size = 1;
    vdi_options.create_disk_size_bytes = options->new_size_mib * 1024ULL * 1024ULL;
    return imgfmt_vdi_file_open_with_options(host_io, &vdi_options, vdi_file);
}
