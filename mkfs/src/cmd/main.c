#include "cli.h"

#include "../fs/formatter.h"
#include "../loader/loader.h"
#include "../partition/partition.h"
#include "../util.h"

#include <img/img_io.h>
#include <img/img_plugin.h>
#include <img/img_status.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define OVERWRITE_PROMPT "是否继续？此操作可能会造成文件原数据损坏或丢失 [y/n]: "
#define REPAIR_PROMPT "检测到镜像可安全修复，是否先修复并继续？[y/n]: "

static void print_summary(const mkfs_options* options, const mkfs_layout* layout) {
    fprintf(
        stdout,
        "formatted path=%s fs=%s partition=%s sector_size=%u align=%u start_lba=%llu sectors=%llu\n",
        options->path,
        mkfs_fs_name(options->fs_kind),
        mkfs_partition_name(options->partition_kind),
        options->sector_size,
        options->align_sectors,
        (unsigned long long)layout->partition_first_lba,
        (unsigned long long)layout->partition_sector_count
    );
}

static void fill_volume_info(const mkfs_layout* layout, mkfs_volume_info* volume) {
    memset(volume, 0, sizeof(*volume));
    volume->size_bytes = layout->partition_size_bytes;
    volume->total_sectors = layout->partition_sector_count;
    volume->start_lba = layout->partition_first_lba;
}

static mkfs_status open_image(
    const mkfs_options* options,
    uint64_t create_disk_size_bytes,
    uint32_t open_flags,
    img_io* backend_io,
    img_open_result* result,
    char* error,
    size_t error_size) {
    if ((options == NULL) || (backend_io == NULL) || (result == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (error != NULL) {
        error[0] = '\0';
    }
    memset(result, 0, sizeof(*result));
    if (options->format_selection == MKFS_FORMAT_SELECTION_EXPLICIT) {
        return mkfs_open_explicit_format(
            options->format_name,
            options->path,
            open_flags,
            options->sector_size,
            create_disk_size_bytes,
            backend_io,
            result,
            error,
            error_size);
    }
    return mkfs_open_auto_format(
        options->path,
        open_flags,
        options->sector_size,
        create_disk_size_bytes,
        backend_io,
        result,
        error,
        error_size);
}

static mkfs_status plan_layout(
    const mkfs_options* options, uint64_t size_bytes, mkfs_layout* layout)
{
    mkfs_status status = mkfs_partition_build_layout(options, size_bytes, layout);
    return status == IMG_STATUS_OK ? mkfs_validate_ntfs_image_size(options, size_bytes) : status;
}

static mkfs_status format_image(
    const mkfs_options* options,
    img_io* backend_io,
    mkfs_layout* layout) {
    img_io volume_io;
    mkfs_volume_info volume;
    mkfs_partition_type partition_type;
    const mkfs_formatter* formatter;
    mkfs_status status;

    formatter = mkfs_select_formatter(options->fs_kind);
    if (formatter == NULL) {
        return IMG_STATUS_UNSUPPORTED;
    }

    status = plan_layout(options, backend_io->size_bytes, layout);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = mkfs_partition_open_volume(backend_io, layout, &volume_io);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    fill_volume_info(layout, &volume);
    status = formatter->format(&volume_io, options, &volume);
    if (status == IMG_STATUS_OK) {
        partition_type.mbr_partition_type = formatter->mbr_partition_type;
        status = mkfs_partition_write_table(backend_io, options, layout, &partition_type);
    }
    if (status == IMG_STATUS_OK) {
        status = img_io_flush(backend_io);
    }

    img_io_close(&volume_io);
    return status;
}

static mkfs_status confirm_action(const char* prompt) {
    char line[64];

    for (;;) {
        size_t index;

        fputs(prompt, stdout);
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL) {
            return IMG_STATUS_ABORTED;
        }

        for (index = 0U; line[index] != '\0'; ++index) {
            unsigned char ch = (unsigned char)line[index];

            if (isspace(ch)) {
                continue;
            }
            if ((ch == 'y') || (ch == 'Y')) {
                return IMG_STATUS_OK;
            }
            if ((ch == 'n') || (ch == 'N')) {
                return IMG_STATUS_ABORTED;
            }
            break;
        }

        fprintf(stderr, "invalid input: please enter y or n\n");
    }
}

static void print_failure(const char* stage, mkfs_status status, const char* error) {
    if ((error != NULL) && (error[0] != '\0')) {
        fprintf(stderr, "%s failed: %s: %s\n", stage, img_status_string(status), error);
    } else {
        fprintf(stderr, "%s failed: %s\n", stage, img_status_string(status));
    }
}

static int cancel_mkfs(mkfs_status status) {
    fprintf(stderr, "mkfs cancelled: %s\n", img_status_string(status));
    return (int)status;
}

int main(int argc, char** argv) {
    mkfs_options options;
    mkfs_layout layout;
    img_io backend_io;
    img_open_result open_result;
    char error[1024];
    mkfs_status status;

    memset(error, 0, sizeof(error));
    status = mkfs_parse_options(argc, argv, &options);
    if (status != IMG_STATUS_OK) {
        if (status == IMG_STATUS_USAGE) {
            mkfs_print_usage(stderr, (argc > 0) ? argv[0] : "yumedisk-mkfs");
        } else {
            fprintf(stderr, "argument error: %s\n", img_status_string(status));
            mkfs_print_usage(stderr, (argc > 0) ? argv[0] : "yumedisk-mkfs");
        }
        return (int)status;
    }

    if (options.list_plugins != 0) {
        status = mkfs_list_plugins(stdout, error, sizeof(error));
        if (status != IMG_STATUS_OK) {
            print_failure("list", status, error);
            return (int)status;
        }
        return 0;
    }

    if (options.has_new_size) {
        uint64_t create_disk_size_bytes = 0U;

        if (!mkfs_compute_new_size_bytes(options.new_size_mib, &create_disk_size_bytes)) {
            print_failure("mkfs", IMG_STATUS_INVALID_ARGUMENT, error);
            return (int)IMG_STATUS_INVALID_ARGUMENT;
        }
        status = open_image(
            &options,
            create_disk_size_bytes,
            (uint32_t)IMG_OPEN_FLAG_MUST_CREATE,
            &backend_io,
            &open_result,
            error,
            sizeof(error));
        if (status != IMG_STATUS_OK) {
            print_failure("mkfs", status, error);
            return (int)status;
        }
    } else {
        uint32_t open_flags = (uint32_t)IMG_OPEN_FLAG_OPEN_EXISTING;

        if (options.assume_repair != 0) {
            open_flags |= (uint32_t)IMG_OPEN_FLAG_SAFE_REPAIR;
        }
        status = open_image(
            &options,
            0U,
            open_flags,
            &backend_io,
            &open_result,
            error,
            sizeof(error));
        if ((status == IMG_STATUS_LAYOUT_ERROR) &&
            (open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE) &&
            (options.assume_repair == 0)) {
            status = confirm_action(REPAIR_PROMPT);
            if (status != IMG_STATUS_OK) {
                return cancel_mkfs(status);
            }
            status = open_image(
                &options,
                0U,
                (uint32_t)(IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR),
                &backend_io,
                &open_result,
                error,
                sizeof(error));
            if (status != IMG_STATUS_OK) {
                print_failure("mkfs", status, error);
                return (int)status;
            }
        } else if (status != IMG_STATUS_OK) {
            print_failure("mkfs", status, error);
            return (int)status;
        }

        if (options.assume_yes == 0) {
            status = confirm_action(OVERWRITE_PROMPT);
            if (status != IMG_STATUS_OK) {
                img_io_close(&backend_io);
                return cancel_mkfs(status);
            }
        }
    }

    error[0] = '\0';
    status = format_image(&options, &backend_io, &layout);
    img_io_close(&backend_io);
    if (status != IMG_STATUS_OK) {
        print_failure("mkfs", status, error);
        return (int)status;
    }

    print_summary(&options, &layout);
    return 0;
}
