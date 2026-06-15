#ifndef YUMEDISK_MKFS_MEDIA_H
#define YUMEDISK_MKFS_MEDIA_H

#include <stddef.h>
#include <stdint.h>

#define MKFS_MAX_PATH_BYTES 4096U

typedef enum mkfs_status {
    MKFS_STATUS_OK = 0,
    MKFS_STATUS_USAGE = 1,
    MKFS_STATUS_INVALID_ARGUMENT = 2,
    MKFS_STATUS_NOT_FOUND = 3,
    MKFS_STATUS_ALREADY_EXISTS = 4,
    MKFS_STATUS_IO_ERROR = 5,
    MKFS_STATUS_UNSUPPORTED = 6,
    MKFS_STATUS_LAYOUT_ERROR = 7,
    MKFS_STATUS_NO_MEMORY = 8,
    MKFS_STATUS_NOT_IMPLEMENTED = 9,
    MKFS_STATUS_ABORTED = 10
} mkfs_status;

typedef struct mkfs_media mkfs_media;

struct mkfs_media {
    void* context;
    uint64_t size_bytes;
    int created;
    mkfs_status (*read_at)(mkfs_media* media, uint64_t offset, void* data, size_t length);
    mkfs_status (*write_at)(mkfs_media* media, uint64_t offset, const void* data, size_t length);
    mkfs_status (*zero_range)(mkfs_media* media, uint64_t offset, uint64_t length);
    mkfs_status (*flush)(mkfs_media* media);
    void (*close)(mkfs_media* media);
};

typedef struct mkfs_raw_file_options {
    const char* path;
    uint32_t sector_size;
    int has_create_size;
    uint64_t create_size_bytes;
} mkfs_raw_file_options;

const char* mkfs_status_string(mkfs_status status);

mkfs_status mkfs_media_read_at(mkfs_media* media, uint64_t offset, void* data, size_t length);
mkfs_status mkfs_media_write_at(mkfs_media* media, uint64_t offset, const void* data, size_t length);
mkfs_status mkfs_media_zero_range(mkfs_media* media, uint64_t offset, uint64_t length);
mkfs_status mkfs_media_flush(mkfs_media* media);
void mkfs_media_close(mkfs_media* media);

mkfs_status mkfs_raw_file_open(const mkfs_raw_file_options* options, mkfs_media* media);

#endif
