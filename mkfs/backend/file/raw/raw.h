#ifndef YUMEDISK_MKFS_BACKEND_FILE_RAW_RAW_H
#define YUMEDISK_MKFS_BACKEND_FILE_RAW_RAW_H

#include "../file.h"

mkfs_status mkfs_raw_file_open(mkfs_backend_io* host_io, mkfs_file* raw_file);

#endif
