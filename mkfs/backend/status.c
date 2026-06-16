#include "../common.h"

const char* mkfs_status_string(mkfs_status status) {
    switch (status) {
    case MKFS_STATUS_OK:
        return "ok";
    case MKFS_STATUS_USAGE:
        return "usage";
    case MKFS_STATUS_INVALID_ARGUMENT:
        return "invalid-argument";
    case MKFS_STATUS_NOT_FOUND:
        return "not-found";
    case MKFS_STATUS_ALREADY_EXISTS:
        return "already-exists";
    case MKFS_STATUS_IO_ERROR:
        return "io-error";
    case MKFS_STATUS_UNSUPPORTED:
        return "unsupported";
    case MKFS_STATUS_LAYOUT_ERROR:
        return "layout-error";
    case MKFS_STATUS_NO_MEMORY:
        return "no-memory";
    case MKFS_STATUS_NOT_IMPLEMENTED:
        return "not-implemented";
    case MKFS_STATUS_ABORTED:
        return "aborted";
    default:
        return "unknown";
    }
}
