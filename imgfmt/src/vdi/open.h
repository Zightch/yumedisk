#ifndef IMGFMT_VDI_OPEN_H
#define IMGFMT_VDI_OPEN_H

#include <img/img_file.h>
#include <img/img_io.h>
#include <img/img_status.h>
#include <imgfmt/imgfmt_vdi.h>

img_status imgfmt_vdi_open_with_options(
    img_io* host_io,
    const imgfmt_vdi_file_options* options,
    img_file* vdi_file);

#endif
