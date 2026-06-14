#ifndef YUMEDISK_MKFS_LAYOUT_H
#define YUMEDISK_MKFS_LAYOUT_H

#include "media.h"
#include "types.h"

mkfs_status mkfs_build_layout(const mkfs_options* options, uint64_t file_size_bytes, mkfs_layout* layout);

#endif
