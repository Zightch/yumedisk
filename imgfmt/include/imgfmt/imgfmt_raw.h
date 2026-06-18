#ifndef IMGFMT_RAW_H
#define IMGFMT_RAW_H

#include <img/img_api.h>
#include <img/img_file.h>
#include <img/img_io.h>

#ifdef __cplusplus
extern "C" {
#endif

IMG_API img_status imgfmt_raw_file_open(img_io* host_io, img_file* raw_file);

#ifdef __cplusplus
}
#endif

#endif
