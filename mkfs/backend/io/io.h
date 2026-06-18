#ifndef YUMEDISK_IMG_IO_H
#define YUMEDISK_IMG_IO_H

#include "../../common.h"

#include <img/img_io.h>

typedef struct img_stdio_file_open_options {
    const char* path;
    uint32_t sector_size;
    int create_if_missing;
    int fail_if_exists;
} img_stdio_file_open_options;

mkfs_status img_stdio_file_open(const img_stdio_file_open_options* options, img_io* io);

#endif
