#ifndef YUMEDISK_MKFS_CLI_H
#define YUMEDISK_MKFS_CLI_H

#include <img/img_status.h>
#include <mkfs/filesystem.h>
#include <mkfs/partition.h>

#include <stdint.h>
#include <stdio.h>

#include "../loader/loader.h"

typedef enum mkfs_format_selection {
    MKFS_FORMAT_SELECTION_AUTO = 0,
    MKFS_FORMAT_SELECTION_EXPLICIT = 1
} mkfs_format_selection;

typedef struct mkfs_options {
    const char* path;
    mkfs_filesystem_kind fs_kind;
    mkfs_partition_kind partition_kind;
    mkfs_format_selection format_selection;
    char format_name[MKFS_FORMAT_NAME_MAX + 1];
    uint32_t sector_size;
    uint32_t align_sectors;
    int assume_yes;
    int assume_repair;
    int list_plugins;
    int has_new_size;
    uint64_t new_size_mib;
    mkfs_partition_plan_handle* planned_partition;
} mkfs_options;

img_status mkfs_parse_options(int argc, char** argv, mkfs_options* options);
void mkfs_options_clear(mkfs_options* options);
img_status mkfs_cli_img_status(mkfs_status status);
void mkfs_print_usage(FILE* stream, const char* program_name);

#endif
