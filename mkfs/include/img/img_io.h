#ifndef YUMEDISK_IMG_IO_H
#define YUMEDISK_IMG_IO_H

#include "img_status.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct img_io img_io;

/*
 * Logical disk exposed by an image format plugin.  Every offset and length
 * addresses the logical disk [0, size_bytes), not a host file.
 */
struct img_io {
    void* context;
    uint64_t size_bytes;
    img_status (*read_at)(img_io* io, uint64_t offset, void* data, size_t length);
    img_status (*write_at)(img_io* io, uint64_t offset, const void* data, size_t length);
    img_status (*fill_range)(img_io* io, uint64_t offset, uint64_t length, uint8_t value);
    img_status (*resize)(img_io* io, uint64_t size_bytes);
    img_status (*flush)(img_io* io);
    void (*close)(img_io* io);
};

static inline img_status img_io_read_at(
    img_io* io,
    uint64_t offset,
    void* data,
    size_t length)
{
    if ((io == NULL) || (io->read_at == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || ((uint64_t)length > (io->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return io->read_at(io, offset, data, length);
}

static inline img_status img_io_write_at(
    img_io* io,
    uint64_t offset,
    const void* data,
    size_t length)
{
    if ((io == NULL) || (io->write_at == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || ((uint64_t)length > (io->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return io->write_at(io, offset, data, length);
}

static inline img_status img_io_fill_range(
    img_io* io,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    if ((io == NULL) || (io->fill_range == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    return io->fill_range(io, offset, length, value);
}

static inline img_status img_io_resize(img_io* io, uint64_t size_bytes)
{
    if ((io == NULL) || (io->resize == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return io->resize(io, size_bytes);
}

static inline img_status img_io_flush(img_io* io)
{
    if ((io == NULL) || (io->flush == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return io->flush(io);
}

static inline void img_io_close(img_io* io)
{
    if (io == NULL) {
        return;
    }
    if (io->close != NULL) {
        io->close(io);
        return;
    }
    io->context = NULL;
    io->size_bytes = 0U;
    io->read_at = NULL;
    io->write_at = NULL;
    io->fill_range = NULL;
    io->resize = NULL;
    io->flush = NULL;
    io->close = NULL;
}

#ifdef __cplusplus
}
#endif

#endif
