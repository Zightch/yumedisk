#include "backend.h"
#include "cli.h"
#include "io.h"
#include "layout.h"
#include "partition.h"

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

int main(int argc, char** argv) {
    mkfs_options options;
    mkfs_file file;
    mkfs_layout layout;
    const mkfs_backend* backend;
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

    backend = mkfs_select_backend(options.fs_kind);
    if (backend == NULL) {
        fprintf(stderr, "unsupported filesystem backend: %s\n", mkfs_fs_name(options.fs_kind));
        return (int)MKFS_STATUS_UNSUPPORTED;
    }

    status = mkfs_file_open(&options, &file);
    if (status != MKFS_STATUS_OK) {
        fprintf(stderr, "open target failed: %s\n", mkfs_status_string(status));
        return (int)status;
    }

    status = mkfs_build_layout(&options, file.size_bytes, &layout);
    if (status != MKFS_STATUS_OK) {
        mkfs_file_close(&file);
        fprintf(stderr, "build layout failed: %s\n", mkfs_status_string(status));
        return (int)status;
    }

    status = backend->format(&file, &options, &layout);
    if (status != MKFS_STATUS_OK) {
        mkfs_file_close(&file);
        fprintf(stderr, "format %s failed: %s\n", backend->name, mkfs_status_string(status));
        return (int)status;
    }

    status = mkfs_write_partition_table(&file, &options, &layout, backend);
    if (status != MKFS_STATUS_OK) {
        mkfs_file_close(&file);
        fprintf(stderr, "write partition table failed: %s\n", mkfs_status_string(status));
        return (int)status;
    }

    status = mkfs_file_flush(&file);
    mkfs_file_close(&file);
    if (status != MKFS_STATUS_OK) {
        fprintf(stderr, "flush target failed: %s\n", mkfs_status_string(status));
        return (int)status;
    }

    print_summary(&options, &layout);
    return 0;
}
