#ifndef YUMEDISK_MKFS_BACKEND_FILE_RAW_H
#define YUMEDISK_MKFS_BACKEND_FILE_RAW_H

#include "../../io.h"

mkfs_status mkfs_raw_file_open(mkfs_io* host_io, mkfs_io* raw_file_io);

#endif
