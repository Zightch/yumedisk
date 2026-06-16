#include "../io.h"

#include <string.h>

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

mkfs_status mkfs_io_read_at(mkfs_io* io, uint64_t offset, void* data, size_t length) {
    if ((io == NULL) || (io->read_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->read_at(io, offset, data, length);
}

mkfs_status mkfs_io_write_at(mkfs_io* io, uint64_t offset, const void* data, size_t length) {
    if ((io == NULL) || (io->write_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->write_at(io, offset, data, length);
}

mkfs_status mkfs_io_byte_range(mkfs_io* io, uint64_t offset, uint64_t length, uint8_t num) {
    if ((io == NULL) || (io->byte_range == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->byte_range(io, offset, length, num);
}

mkfs_status mkfs_io_flush(mkfs_io* io) {
    if ((io == NULL) || (io->flush == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->flush(io);
}

void mkfs_io_close(mkfs_io* io) {
    if (io == NULL) {
        return;
    }
    if (io->close != NULL) {
        io->close(io);
        return;
    }
    memset(io, 0, sizeof(*io));
}
