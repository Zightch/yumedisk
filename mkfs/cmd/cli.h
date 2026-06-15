#ifndef YUMEDISK_MKFS_CLI_H
#define YUMEDISK_MKFS_CLI_H

#include "../common.h"

#include <stdio.h>

mkfs_status mkfs_parse_options(int argc, char** argv, mkfs_options* options);
void mkfs_print_usage(FILE* stream, const char* program_name);

#endif
