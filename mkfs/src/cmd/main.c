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

static mkfs_status open_format_io(
    const mkfs_options* options,
    uint64_t create_disk_size_bytes,
    img_io* backend_io,
    char* error,
    size_t error_size) {
    uint32_t open_flags;

    if ((options == NULL) || (backend_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (error != NULL) {
        error[0] = '\0';
    }
    if (options->has_new_size) {
        open_flags = (uint32_t)IMG_OPEN_FLAG_MUST_CREATE;
    } else {
        open_flags = (uint32_t)(IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR);
    }
    if (options->format_selection == MKFS_FORMAT_SELECTION_EXPLICIT) {
        return mkfs_open_explicit_format(
            options->format_name,
            options->path,
            open_flags,
            options->sector_size,
            create_disk_size_bytes,
            backend_io,
            error,
            error_size);
    }
    return mkfs_open_auto_format(
        options->path,
        open_flags,
        options->sector_size,
        create_disk_size_bytes,
        backend_io,
        error,
        error_size);
}

static mkfs_status probe_layout(
    const mkfs_options* options,
    mkfs_layout* layout,
    char* error,
    size_t error_size) {
    img_io backend_io;
    uint64_t size_bytes;
    mkfs_status status;

    if ((options == NULL) || (layout == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(layout, 0, sizeof(*layout));
    if (options->has_new_size) {
        if (!mkfs_compute_new_size_bytes(options->new_size_mib, &size_bytes)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        status = mkfs_partition_build_layout(options, size_bytes, layout);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        return mkfs_validate_ntfs_image_size(options, size_bytes);
    }

    status = open_format_io(options, 0U, &backend_io, error, error_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = mkfs_partition_build_layout(options, backend_io.size_bytes, layout);
    if (status == IMG_STATUS_OK) {
        status = mkfs_validate_ntfs_image_size(options, backend_io.size_bytes);
    }
    img_io_close(&backend_io);
    return status;
}

static mkfs_status run_mkfs(
    const mkfs_options* options,
    mkfs_layout* layout,
    char* error,
    size_t error_size) {
    img_io backend_io;
    img_io volume_io;
    mkfs_volume_info volume;
    mkfs_partition_type partition_type;
    const mkfs_formatter* formatter;
    uint64_t create_disk_size_bytes = 0U;
    mkfs_status status;

    if ((options == NULL) || (layout == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    formatter = mkfs_select_formatter(options->fs_kind);
    if (formatter == NULL) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (options->has_new_size) {
        if (!mkfs_compute_new_size_bytes(options->new_size_mib, &create_disk_size_bytes)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    }

    status = open_format_io(options, create_disk_size_bytes, &backend_io, error, error_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = mkfs_partition_build_layout(options, backend_io.size_bytes, layout);
    if (status == IMG_STATUS_OK) {
        status = mkfs_validate_ntfs_image_size(options, backend_io.size_bytes);
    }
    if (status != IMG_STATUS_OK) {
        img_io_close(&backend_io);
        return status;
    }

    status = mkfs_partition_open_volume(&backend_io, layout, &volume_io);
    if (status != IMG_STATUS_OK) {
        img_io_close(&backend_io);
        return status;
    }

    fill_volume_info(layout, &volume);
    status = formatter->format(&volume_io, options, &volume);
    if (status == IMG_STATUS_OK) {
        partition_type.mbr_partition_type = formatter->mbr_partition_type;
        status = mkfs_partition_write_table(&backend_io, options, layout, &partition_type);
    }
    if (status == IMG_STATUS_OK) {
        status = img_io_flush(&backend_io);
    }

    img_io_close(&volume_io);
    img_io_close(&backend_io);
    return status;
}

static mkfs_status confirm_format(void) {
    char line[64];

    for (;;) {
        size_t index;

        fprintf(stdout, "是否继续？此操作可能会造成文件原数据损坏或丢失 [y/n]: ");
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

int main(int argc, char** argv) {
    mkfs_options options;
    mkfs_layout layout;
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

    if (!options.has_new_size) {
        status = probe_layout(&options, &layout, error, sizeof(error));
        if (status != IMG_STATUS_OK) {
            print_failure("mkfs", status, error);
            return (int)status;
        }

        if (!options.assume_yes) {
            status = confirm_format();
            if (status != IMG_STATUS_OK) {
                fprintf(stderr, "mkfs cancelled: %s\n", img_status_string(status));
                return (int)status;
            }
        }
    }

    error[0] = '\0';
    status = run_mkfs(&options, &layout, error, sizeof(error));
    if (status != IMG_STATUS_OK) {
        print_failure("mkfs", status, error);
        return (int)status;
    }

    print_summary(&options, &layout);
    return 0;
}
