#include "io.h"

#include <string.h>

static mkfs_status validate_access_range(uint64_t size_bytes, uint64_t offset, uint64_t length) {
    if (offset > size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (length > (size_bytes - offset)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    return MKFS_STATUS_OK;
}

mkfs_status img_io_read_at(img_io* io, uint64_t offset, void* data, size_t length) {
    mkfs_status status;

    if ((io == NULL) || (io->read_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(io->size_bytes, offset, (uint64_t)length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return io->read_at(io, offset, data, length);
}

mkfs_status img_io_write_at(img_io* io, uint64_t offset, const void* data, size_t length) {
    mkfs_status status;

    if ((io == NULL) || (io->write_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(io->size_bytes, offset, (uint64_t)length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return io->write_at(io, offset, data, length);
}

mkfs_status img_io_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value) {
    mkfs_status status;

    if ((io == NULL) || (io->fill_range == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(io->size_bytes, offset, length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return io->fill_range(io, offset, length, value);
}

mkfs_status img_io_grow(img_io* io, uint64_t size_bytes) {
    if ((io == NULL) || (io->grow == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->grow(io, size_bytes);
}

mkfs_status img_io_shrink(img_io* io, uint64_t size_bytes) {
    if ((io == NULL) || (io->shrink == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->shrink(io, size_bytes);
}

mkfs_status img_io_flush(img_io* io) {
    if ((io == NULL) || (io->flush == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->flush(io);
}

void img_io_close(img_io* io) {
    if (io == NULL) {
        return;
    }
    if (io->close != NULL) {
        io->close(io);
        return;
    }
    memset(io, 0, sizeof(*io));
}
