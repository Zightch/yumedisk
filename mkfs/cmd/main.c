#include "cli.h"

#include "../backend/backend.h"
#include "../fs/formatter.h"
#include "../io.h"
#include "../partition/partition.h"
#include "../util.h"

#include <ctype.h>
#include <string.h>
#include <stdio.h>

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

static void fill_raw_file_options(const mkfs_options* options, mkfs_raw_file_options* raw_file_options) {
    memset(raw_file_options, 0, sizeof(*raw_file_options));
    raw_file_options->path = options->path;
    raw_file_options->sector_size = options->sector_size;
    raw_file_options->has_create_size = options->has_new_size;
    raw_file_options->create_size_bytes = options->new_size_mib * 1024ULL * 1024ULL;
}

static void fill_volume_info(const mkfs_layout* layout, mkfs_volume_info* volume) {
    memset(volume, 0, sizeof(*volume));
    volume->size_bytes = layout->partition_size_bytes;
    volume->total_sectors = layout->partition_sector_count;
    volume->start_lba = layout->partition_first_lba;
}

static mkfs_status probe_layout(const mkfs_options* options, mkfs_layout* layout) {
    mkfs_raw_file_options raw_file_options;
    mkfs_io backend_io;
    uint64_t size_bytes;
    mkfs_status status;

    if ((options == NULL) || (layout == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(layout, 0, sizeof(*layout));
    if (options->has_new_size) {
        size_bytes = options->new_size_mib * 1024ULL * 1024ULL;
        return mkfs_partition_build_layout(options, size_bytes, layout);
    }

    fill_raw_file_options(options, &raw_file_options);
    status = mkfs_raw_file_open(&raw_file_options, &backend_io);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = mkfs_partition_build_layout(options, backend_io.size_bytes, layout);
    mkfs_io_close(&backend_io);
    return status;
}

static mkfs_status run_mkfs(const mkfs_options* options, mkfs_layout* layout) {
    mkfs_raw_file_options raw_file_options;
    mkfs_io backend_io;
    mkfs_io volume_io;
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

    fill_raw_file_options(options, &raw_file_options);
    status = mkfs_raw_file_open(&raw_file_options, &backend_io);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = mkfs_partition_build_layout(options, backend_io.size_bytes, layout);
    if (status != MKFS_STATUS_OK) {
        mkfs_io_close(&backend_io);
        return status;
    }

    status = mkfs_partition_open_volume(&backend_io, layout, &volume_io);
    if (status != MKFS_STATUS_OK) {
        mkfs_io_close(&backend_io);
        return status;
    }

    fill_volume_info(layout, &volume);
    status = formatter->format(&volume_io, options, &volume);
    if (status == MKFS_STATUS_OK) {
        partition_type.mbr_partition_type = formatter->mbr_partition_type;
        status = mkfs_partition_write_table(&backend_io, options, layout, &partition_type);
    }
    if (status == MKFS_STATUS_OK) {
        status = mkfs_io_flush(&backend_io);
    }

    mkfs_io_close(&volume_io);
    mkfs_io_close(&backend_io);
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
