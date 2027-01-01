#ifndef YUMEDISK_MKFS_STATUS_H
#define YUMEDISK_MKFS_STATUS_H

#include <byteio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum mkfs_status {
    MKFS_STATUS_OK = 0,
    MKFS_STATUS_INVALID_ARGUMENT = 1,
    MKFS_STATUS_IO_ERROR = 2,
    MKFS_STATUS_UNSUPPORTED = 3,
    MKFS_STATUS_LAYOUT_ERROR = 4,
    MKFS_STATUS_NO_MEMORY = 5,
    MKFS_STATUS_ABORTED = 6
} mkfs_status;

const char* mkfs_status_string(mkfs_status status);

/* Explicit conversion at the ByteIO boundary; never cast status values. */
static inline mkfs_status mkfs_status_from_byteio(byteio_status status)
{
    switch (status) {
    case BYTEIO_STATUS_OK:
        return MKFS_STATUS_OK;
    case BYTEIO_STATUS_INVALID_ARGUMENT:
    case BYTEIO_STATUS_OUT_OF_RANGE:
        return MKFS_STATUS_INVALID_ARGUMENT;
    case BYTEIO_STATUS_READ_ONLY:
    case BYTEIO_STATUS_UNSUPPORTED:
        return MKFS_STATUS_UNSUPPORTED;
    case BYTEIO_STATUS_INVALID_STATE:
        return MKFS_STATUS_ABORTED;
    case BYTEIO_STATUS_IO_ERROR:
    default:
        return MKFS_STATUS_IO_ERROR;
    }
}

#ifdef __cplusplus
}
#endif

#endif
