#ifndef IMGFMT_VDI_H
#define IMGFMT_VDI_H

#include "img_api.h"
#include "img_file.h"
#include "img_io.h"

#ifdef __cplusplus
extern "C" {
#endif

IMG_API img_status imgfmt_vdi_file_open(img_io* host_io, img_file* vdi_file);

#ifdef __cplusplus
}
#endif

#endif
