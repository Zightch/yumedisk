#include "cli.h"

#include "../backend/file/file.h"
#include "../backend/io/io.h"
#include "../backend/status.h"
#include "../fs/formatter.h"
#include "../fs/ntfs/ntfs.h"
#include "../partition/partition.h"
#include "../util.h"

#include <img/img_format.h>
#include <img/img_open.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int mkfs_path_has_extension(const char* path, const char* extension) {
    size_t path_length;
    size_t extension_length;
    size_t index;

    if ((path == NULL) || (extension == NULL)) {
        return 0;
    }

    path_length = strlen(path);
    extension_length = strlen(extension);
    if (path_length < extension_length) {
        return 0;
    }

    for (index = 0U; index < extension_length; ++index) {
        unsigned char lhs = (unsigned char)path[(path_length - extension_length) + index];
        unsigned char rhs = (unsigned char)extension[index];

        if (tolower(lhs) != tolower(rhs)) {
            return 0;
        }
    }
    return 1;
}

static img_format_kind select_create_file_format(const mkfs_options* options) {
    if ((options != NULL) && mkfs_path_has_extension(options->path, ".vdi")) {
        return IMG_FORMAT_VDI;
    }
    return IMG_FORMAT_RAW;
}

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

static void fill_io_options(const mkfs_options* options, img_stdio_file_open_options* io_options) {
    memset(io_options, 0, sizeof(*io_options));
    io_options->path = options->path;
    io_options->sector_size = options->sector_size;
    io_options->create_if_missing = options->has_new_size;
    io_options->fail_if_exists = options->has_new_size;
}

static void fill_volume_info(const mkfs_layout* layout, mkfs_volume_info* volume) {
    memset(volume, 0, sizeof(*volume));
    volume->size_bytes = layout->partition_size_bytes;
    volume->total_sectors = layout->partition_sector_count;
    volume->start_lba = layout->partition_first_lba;
}

static mkfs_status validate_ntfs_image_size(const mkfs_options* options, uint64_t image_size_bytes) {
    if ((options->fs_kind == MKFS_FS_NTFS) && (image_size_bytes < NTFS_MIN_IMAGE_SIZE_BYTES)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status open_backend_file(
    img_io* host_io,
    const mkfs_options* options,
    img_file* backend_file) {
    img_file_open_options open_options;
    img_format_kind open_format;
    uint64_t create_disk_size_bytes = 0U;

    if ((host_io == NULL) || (options == NULL) || (backend_file == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(&open_options, 0, sizeof(open_options));
    open_format = options->image_format;
    if (options->has_new_size && (open_format == IMG_FORMAT_AUTO)) {
        open_format = select_create_file_format(options);
    }
    open_options.format = open_format;
    open_options.open_flags = IMG_OPEN_FLAG_SAFE_REPAIR;
    if (options->has_new_size) {
        if (!mkfs_compute_new_size_bytes(options->new_size_mib, &create_disk_size_bytes)) {
            return MKFS_STATUS_INVALID_ARGUMENT;
        }
        open_options.open_flags |= IMG_OPEN_FLAG_CREATE_IF_EMPTY;
        open_options.create_disk_size_bytes = create_disk_size_bytes;
    }
    return img_file_open(host_io, &open_options, backend_file);
}

static mkfs_status probe_layout(const mkfs_options* options, mkfs_layout* layout) {
    img_stdio_file_open_options io_options;
    img_io host_io;
    img_file backend_file;
    uint64_t size_bytes;
    mkfs_status status;

    if ((options == NULL) || (layout == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(layout, 0, sizeof(*layout));
    if (options->has_new_size) {
        if (!mkfs_compute_new_size_bytes(options->new_size_mib, &size_bytes)) {
            return MKFS_STATUS_INVALID_ARGUMENT;
        }
        return mkfs_partition_build_layout(options, size_bytes, layout);
    }

    fill_io_options(options, &io_options);
    status = img_stdio_file_open(&io_options, &host_io);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = open_backend_file(&host_io, options, &backend_file);
    if (status != MKFS_STATUS_OK) {
        img_io_close(&host_io);
        return status;
    }

    status = validate_ntfs_image_size(options, backend_file.size_bytes);
    if (status == MKFS_STATUS_OK) {
        status = mkfs_partition_build_layout(options, backend_file.size_bytes, layout);
    }
    img_file_close(&backend_file);
    img_io_close(&host_io);
    return status;
}

static mkfs_status run_mkfs(const mkfs_options* options, mkfs_layout* layout) {
    img_stdio_file_open_options io_options;
    img_io host_io;
    img_file backend_file;
    img_file volume_file;
    mkfs_volume_info volume;
    mkfs_partition_type partition_type;
    const mkfs_formatter* formatter;
    mkfs_status status;

    if ((options == NULL) || (layout == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    formatter = mkfs_select_formatter(options->fs_kind);
    if (formatter == NULL) {
        return MKFS_STATUS_UNSUPPORTED;
    }

    fill_io_options(options, &io_options);
    status = img_stdio_file_open(&io_options, &host_io);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = open_backend_file(&host_io, options, &backend_file);
    if (status != MKFS_STATUS_OK) {
        img_io_close(&host_io);
        return status;
    }

    status = validate_ntfs_image_size(options, backend_file.size_bytes);
    if (status != MKFS_STATUS_OK) {
        img_file_close(&backend_file);
        img_io_close(&host_io);
        return status;
    }

    status = mkfs_partition_build_layout(options, backend_file.size_bytes, layout);
    if (status != MKFS_STATUS_OK) {
        img_file_close(&backend_file);
        img_io_close(&host_io);
        return status;
    }

    status = mkfs_partition_open_volume(&backend_file, layout, &volume_file);
    if (status != MKFS_STATUS_OK) {
        img_file_close(&backend_file);
        img_io_close(&host_io);
        return status;
    }

    fill_volume_info(layout, &volume);
    status = formatter->format(&volume_file, options, &volume);
    if (status == MKFS_STATUS_OK) {
        partition_type.mbr_partition_type = formatter->mbr_partition_type;
        status = mkfs_partition_write_table(&backend_file, options, layout, &partition_type);
    }
    if (status == MKFS_STATUS_OK) {
        status = img_file_flush(&backend_file);
    }

    img_file_close(&volume_file);
    img_file_close(&backend_file);
    img_io_close(&host_io);
    return status;
}

static mkfs_status confirm_format(void) {
    char line[64];

    for (;;) {
        size_t index;

        fprintf(stdout, "是否继续？此操作可能会造成文件原数据损坏或丢失 [y/n]: ");
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL) {
            return MKFS_STATUS_ABORTED;
        }

        for (index = 0U; line[index] != '\0'; ++index) {
            unsigned char ch = (unsigned char)line[index];

            if (isspace(ch)) {
                continue;
            }
            if ((ch == 'y') || (ch == 'Y')) {
                return MKFS_STATUS_OK;
            }
            if ((ch == 'n') || (ch == 'N')) {
                return MKFS_STATUS_ABORTED;
            }
            break;
        }

        fprintf(stderr, "invalid input: please enter y or n\n");
    }
}

int main(int argc, char** argv) {
    mkfs_options options;
    mkfs_layout layout;
    mkfs_status status;

    status = mkfs_parse_options(argc, argv, &options);
    if (status != MKFS_STATUS_OK) {
        if (status == MKFS_STATUS_USAGE) {
            mkfs_print_usage(stderr, (argc > 0) ? argv[0] : "yumedisk-mkfs");
        } else {
            fprintf(stderr, "argument error: %s\n", mkfs_status_string(status));
            mkfs_print_usage(stderr, (argc > 0) ? argv[0] : "yumedisk-mkfs");
        }
        return (int)status;
    }

    if (!options.has_new_size) {
        status = probe_layout(&options, &layout);
        if (status != MKFS_STATUS_OK) {
            fprintf(stderr, "mkfs failed: %s\n", mkfs_status_string(status));
            return (int)status;
        }

        if (!options.assume_yes) {
            status = confirm_format();
            if (status != MKFS_STATUS_OK) {
                fprintf(stderr, "mkfs cancelled: %s\n", mkfs_status_string(status));
                return (int)status;
            }
        }
    }

    status = run_mkfs(&options, &layout);
    if (status != MKFS_STATUS_OK) {
        fprintf(stderr, "mkfs failed: %s\n", mkfs_status_string(status));
        return (int)status;
    }

    print_summary(&options, &layout);
    return 0;
}
