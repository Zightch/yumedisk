#include "fs.h"

#include "formatter.h"
#include "layout.h"
#include "partition.h"

#include <string.h>

static void fill_raw_file_options(const mkfs_options* options, mkfs_raw_file_options* raw_file_options) {
    memset(raw_file_options, 0, sizeof(*raw_file_options));
    raw_file_options->path = options->path;
    raw_file_options->sector_size = options->sector_size;
    raw_file_options->has_create_size = options->has_new_size;
    raw_file_options->create_size_bytes = options->new_size_mib * 1024ULL * 1024ULL;
}

mkfs_status mkfs_probe(const mkfs_options* options, mkfs_layout* layout) {
    mkfs_raw_file_options raw_file_options;
    mkfs_media media;
    const mkfs_formatter* formatter;
    uint64_t size_bytes;
    mkfs_status status;

    if ((options == NULL) || (layout == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(layout, 0, sizeof(*layout));
    formatter = mkfs_select_formatter(options->fs_kind);
    if (formatter == NULL) {
        return MKFS_STATUS_UNSUPPORTED;
    }

    if (options->has_new_size) {
        size_bytes = options->new_size_mib * 1024ULL * 1024ULL;
        return mkfs_build_layout(options, size_bytes, layout);
    }

    fill_raw_file_options(options, &raw_file_options);
    status = mkfs_raw_file_open(&raw_file_options, &media);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = mkfs_build_layout(options, media.size_bytes, layout);
    mkfs_media_close(&media);
    return status;
}

mkfs_status mkfs_run(const mkfs_options* options, mkfs_layout* layout) {
    mkfs_raw_file_options raw_file_options;
    mkfs_media media;
    const mkfs_formatter* formatter;
    mkfs_status status;

    if ((options == NULL) || (layout == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(layout, 0, sizeof(*layout));
    formatter = mkfs_select_formatter(options->fs_kind);
    if (formatter == NULL) {
        return MKFS_STATUS_UNSUPPORTED;
    }

    fill_raw_file_options(options, &raw_file_options);
    status = mkfs_raw_file_open(&raw_file_options, &media);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = mkfs_build_layout(options, media.size_bytes, layout);
    if (status != MKFS_STATUS_OK) {
        mkfs_media_close(&media);
        return status;
    }

    status = formatter->format(&media, options, layout);
    if (status != MKFS_STATUS_OK) {
        mkfs_media_close(&media);
        return status;
    }

    status = mkfs_write_partition_table(&media, options, layout, formatter);
    if (status != MKFS_STATUS_OK) {
        mkfs_media_close(&media);
        return status;
    }

    status = mkfs_media_flush(&media);
    mkfs_media_close(&media);
    return status;
}
