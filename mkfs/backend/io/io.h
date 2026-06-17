#ifndef YUMEDISK_IMG_IO_H
#define YUMEDISK_IMG_IO_H

#include "../../common.h"

#include <img-format/img_io.h>

mkfs_status img_stdio_file_open(const img_io_options* options, img_io* io);

#endif
