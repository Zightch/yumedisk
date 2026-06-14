#include "cli.h"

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

    status = mkfs_run(&options, &layout);
    if (status != MKFS_STATUS_OK) {
        fprintf(stderr, "mkfs failed: %s\n", mkfs_status_string(status));
        return (int)status;
    }

    print_summary(&options, &layout);
    return 0;
}
