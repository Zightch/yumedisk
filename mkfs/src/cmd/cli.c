#include "cli.h"

#include "../common/util.h"
#include "../loader/loader.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static int strings_equal_ignore_case(const char* lhs, const char* rhs) {
    while ((*lhs != '\0') && (*rhs != '\0')) {
        if (tolower((unsigned char)*lhs) != tolower((unsigned char)*rhs)) {
            return 0;
        }
        ++lhs;
        ++rhs;
    }
    return (*lhs == '\0') && (*rhs == '\0');
}

static img_status parse_u32(const char* text, uint32_t* value) {
    char* end = NULL;
    unsigned long parsed;

    if ((text == NULL) || (value == NULL) || (text[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    parsed = strtoul(text, &end, 10);
    if ((end == NULL) || (*end != '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (parsed > 0xFFFFFFFFUL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    *value = (uint32_t)parsed;
    return IMG_STATUS_OK;
}

static img_status parse_u64(const char* text, uint64_t* value) {
    char* end = NULL;
#if defined(_MSC_VER)
    unsigned __int64 parsed;

    if ((text == NULL) || (value == NULL) || (text[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    parsed = _strtoui64(text, &end, 10);
#else
    unsigned long long parsed;

    if ((text == NULL) || (value == NULL) || (text[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    parsed = strtoull(text, &end, 10);
#endif
    if ((end == NULL) || (*end != '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    *value = (uint64_t)parsed;
    return IMG_STATUS_OK;
}

static mkfs_filesystem_kind parse_fs_kind(const char* text) {
    if (strings_equal_ignore_case(text, "fat16")) {
        return MKFS_FILESYSTEM_FAT16;
    }
    if (strings_equal_ignore_case(text, "fat32")) {
        return MKFS_FILESYSTEM_FAT32;
    }
    if (strings_equal_ignore_case(text, "ntfs")) {
        return MKFS_FILESYSTEM_NTFS;
    }
    if (strings_equal_ignore_case(text, "exfat")) {
        return MKFS_FILESYSTEM_EXFAT;
    }
    return MKFS_FILESYSTEM_INVALID;
}

static mkfs_partition_kind parse_partition_kind(const char* text) {
    if (strings_equal_ignore_case(text, "gpt") || strings_equal_ignore_case(text, "guid")) {
        return MKFS_PARTITION_GPT;
    }
    if (strings_equal_ignore_case(text, "mbr")) {
        return MKFS_PARTITION_MBR;
    }
    return MKFS_PARTITION_INVALID;
}

static img_status parse_format_option(const char* text, mkfs_options* options) {
    img_status status;

    if ((text == NULL) || (text[0] == '\0') || (options == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (strings_equal_ignore_case(text, "auto")) {
        options->format_selection = MKFS_FORMAT_SELECTION_AUTO;
        options->format_name[0] = '\0';
        return IMG_STATUS_OK;
    }
    status = mkfs_format_name_normalize(text, options->format_name, sizeof(options->format_name));
    if (status != IMG_STATUS_OK) {
        options->format_name[0] = '\0';
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    options->format_selection = MKFS_FORMAT_SELECTION_EXPLICIT;
    return IMG_STATUS_OK;
}

img_status mkfs_cli_img_status(mkfs_status status) {
    switch (status) {
    case MKFS_STATUS_OK:
        return IMG_STATUS_OK;
    case MKFS_STATUS_INVALID_ARGUMENT:
        return IMG_STATUS_INVALID_ARGUMENT;
    case MKFS_STATUS_IO_ERROR:
        return IMG_STATUS_IO_ERROR;
    case MKFS_STATUS_UNSUPPORTED:
        return IMG_STATUS_UNSUPPORTED;
    case MKFS_STATUS_LAYOUT_ERROR:
        return IMG_STATUS_LAYOUT_ERROR;
    case MKFS_STATUS_NO_MEMORY:
        return IMG_STATUS_NO_MEMORY;
    case MKFS_STATUS_ABORTED:
        return IMG_STATUS_ABORTED;
    default:
        return IMG_STATUS_IO_ERROR;
    }
}

void mkfs_options_clear(mkfs_options* options) {
    if (options == NULL) {
        return;
    }
    mkfs_partition_plan_destroy(options->planned_partition);
    options->planned_partition = NULL;
}

static img_status validate_ntfs_options(const mkfs_options* options) {
    if ((options == NULL) || (options->fs_kind != MKFS_FILESYSTEM_NTFS)) {
        return IMG_STATUS_OK;
    }
    if ((options->sector_size != 512U) && (options->sector_size != 4096U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return IMG_STATUS_OK;
}

static img_status validate_options(mkfs_options* options) {
    uint64_t new_size_bytes;
    mkfs_partition_request partition_request;
    mkfs_status plan_status;

    if ((options == NULL) || (options->path == NULL) || (options->path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (options->fs_kind == MKFS_FILESYSTEM_INVALID) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (options->partition_kind == MKFS_PARTITION_INVALID) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((options->format_selection != MKFS_FORMAT_SELECTION_AUTO) &&
        (options->format_selection != MKFS_FORMAT_SELECTION_EXPLICIT)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((options->format_selection == MKFS_FORMAT_SELECTION_EXPLICIT) &&
        (options->format_name[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!mkfs_is_valid_sector_size(options->sector_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (options->align_sectors == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (options->has_new_size && (options->new_size_mib == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    {
        img_status ntfs_status = validate_ntfs_options(options);
        if (ntfs_status != IMG_STATUS_OK) {
            return ntfs_status;
        }
    }
    if (!options->has_new_size) {
        return IMG_STATUS_OK;
    }
    if (!mkfs_compute_new_size_bytes(options->new_size_mib, &new_size_bytes)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    partition_request.kind = options->partition_kind;
    partition_request.sector_size = options->sector_size;
    partition_request.align_sectors = options->align_sectors;
    plan_status = mkfs_partition_plan_prepare(
        new_size_bytes,
        &partition_request,
        &options->planned_partition);
    if (plan_status != MKFS_STATUS_OK) {
        options->planned_partition = NULL;
        return mkfs_cli_img_status(plan_status);
    }
    if (options->fs_kind == MKFS_FILESYSTEM_NTFS) {
        if (mkfs_filesystem_validate_image_size(MKFS_FILESYSTEM_NTFS, new_size_bytes) != MKFS_STATUS_OK) {
            mkfs_options_clear(options);
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    }
    return IMG_STATUS_OK;
}

img_status mkfs_parse_options(int argc, char** argv, mkfs_options* options) {
    int index;

    if (options == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(options, 0, sizeof(*options));
    options->sector_size = 512U;
    options->align_sectors = 8U;
    options->partition_kind = MKFS_PARTITION_GPT;
    options->format_selection = MKFS_FORMAT_SELECTION_AUTO;
    options->format_name[0] = '\0';

    for (index = 1; index < argc; ++index) {
        const char* argument = argv[index];

        if ((strcmp(argument, "--help") == 0) || (strcmp(argument, "-h") == 0)) {
            return IMG_STATUS_USAGE;
        }
        if ((strcmp(argument, "--list") == 0) || (strcmp(argument, "-ls") == 0)) {
            options->list_plugins = 1;
            return IMG_STATUS_OK;
        }
        if ((strcmp(argument, "--yes") == 0) || (strcmp(argument, "-y") == 0)) {
            options->assume_yes = 1;
            continue;
        }
        if ((strcmp(argument, "--repair") == 0) || (strcmp(argument, "-r") == 0)) {
            options->assume_repair = 1;
            continue;
        }
        if ((strcmp(argument, "--file-system") == 0) || (strcmp(argument, "-fs") == 0)) {
            if ((index + 1) >= argc) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            options->fs_kind = parse_fs_kind(argv[++index]);
            continue;
        }
        if (strcmp(argument, "--path") == 0) {
            if ((index + 1) >= argc) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            options->path = argv[++index];
            continue;
        }
        if ((strcmp(argument, "--format") == 0) || (strcmp(argument, "-fmt") == 0)) {
            if ((index + 1) >= argc) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            if (parse_format_option(argv[++index], options) != IMG_STATUS_OK) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            continue;
        }
        if ((strcmp(argument, "--sector-size") == 0) || (strcmp(argument, "-s") == 0)) {
            if (((index + 1) >= argc) || (parse_u32(argv[++index], &options->sector_size) != IMG_STATUS_OK)) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            continue;
        }
        if ((strcmp(argument, "--align") == 0) || (strcmp(argument, "-a") == 0)) {
            if (((index + 1) >= argc) || (parse_u32(argv[++index], &options->align_sectors) != IMG_STATUS_OK)) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            continue;
        }
        if (strcmp(argument, "--partition") == 0) {
            if ((index + 1) >= argc) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            options->partition_kind = parse_partition_kind(argv[++index]);
            continue;
        }
        if ((strcmp(argument, "--new") == 0) || (strcmp(argument, "-n") == 0)) {
            if (((index + 1) >= argc) || (parse_u64(argv[++index], &options->new_size_mib) != IMG_STATUS_OK)) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            options->has_new_size = 1;
            continue;
        }
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    return validate_options(options);
}

void mkfs_print_usage(FILE* stream, const char* program_name) {
    fprintf(
        stream,
        "usage: %s --file-system <fat16|fat32|ntfs|exfat> --path <file> [options]\n"
        "  --path <file>              target image file path\n"
        "  --file-system, -fs <fs>    filesystem: fat16, fat32, ntfs, exfat\n"
        "  --format, -fmt <auto|name> format plugin name, default auto\n"
        "  --sector-size, -s <bytes>  sector size, default 512\n"
        "  --align, -a <sectors>      alignment in sectors, default 8\n"
        "  --partition <gpt|mbr>      partition table, default gpt\n"
        "  --new, -n <MiB>            create new image file with the given size\n"
        "  --repair, -r               repair a safely repairable existing image\n"
        "  --yes, -y                  skip confirmation when formatting an existing file\n"
        "  --list, -ls                list available format plugins and exit\n"
        "  --help, -h                 show this help and exit\n",
        (program_name != NULL) ? program_name : "yumedisk-mkfs"
    );
}
