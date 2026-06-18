#ifndef YUMEDISK_IMG_VDI_FILE_H
#define YUMEDISK_IMG_VDI_FILE_H

#include "../../../common.h"
#include "../../io/io.h"
#include "../file.h"

mkfs_status img_vdi_file_open(img_io* host_io, const mkfs_options* options, img_file* vdi_file);

#endif
