#ifndef YUMEDISK_MKFS_CLI_H
#define YUMEDISK_MKFS_CLI_H

#include "../common.h"

#include <stdio.h>

mkfs_status mkfs_parse_options(int argc, char** argv, mkfs_options* options);
mkfs_status mkfs_validate_ntfs_image_size(const mkfs_options* options, uint64_t image_size_bytes);
void mkfs_print_usage(FILE* stream, const char* program_name);

#endif
