#ifndef YUMEDISK_BYTEIO_H
#define YUMEDISK_BYTEIO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BYTEIO_ABI_VERSION 1u

#if defined(_WIN32)
    #define BYTEIO_CALL __cdecl
    #define BYTEIO_EXPORT __declspec(dllexport)
#elif defined(__GNUC__)
    #define BYTEIO_CALL
    #define BYTEIO_EXPORT __attribute__((visibility("default")))
#else
    #define BYTEIO_CALL
    #define BYTEIO_EXPORT
#endif

typedef struct byteio byteio;

typedef enum byteio_status {
    BYTEIO_STATUS_OK = 0,
    BYTEIO_STATUS_INVALID_ARGUMENT = 1,
    BYTEIO_STATUS_OUT_OF_RANGE = 2,
    BYTEIO_STATUS_READ_ONLY = 3,
    BYTEIO_STATUS_IO_ERROR = 4,
    BYTEIO_STATUS_UNSUPPORTED = 5,
    BYTEIO_STATUS_INVALID_STATE = 6
} byteio_status;

typedef byteio_status (BYTEIO_CALL *byteio_read_fn)(
    byteio* io,
    uint64_t offset,
    void* data,
    uint64_t length);
typedef byteio_status (BYTEIO_CALL *byteio_write_fn)(
    byteio* io,
    uint64_t offset,
    const void* data,
    uint64_t length);
typedef byteio_status (BYTEIO_CALL *byteio_fill_fn)(
    byteio* io,
    uint64_t offset,
    uint64_t length,
    uint8_t value);
typedef byteio_status (BYTEIO_CALL *byteio_flush_fn)(byteio* io);

/* Stable layout shared by C, Rust and Go. Do not reorder or add fields. */
struct byteio {
    uint32_t abi_version;
    uint32_t struct_size;
    void* context;
    uint64_t size_bytes;
    byteio_read_fn read_at;
    byteio_write_fn write_at;
    byteio_fill_fn fill_range;
    byteio_flush_fn flush;
};

static inline int byteio_is_valid(const byteio* io)
{
    return (io != NULL) &&
           (io->abi_version == BYTEIO_ABI_VERSION) &&
           (io->struct_size == (uint32_t)sizeof(byteio)) &&
           (io->read_at != NULL) &&
           (io->write_at != NULL) &&
           (io->fill_range != NULL) &&
           (io->flush != NULL);
}

/* Check offset <= size, then length <= size - offset without wrapping. */
static inline byteio_status byteio_check_range(const byteio* io, uint64_t offset, uint64_t length)
{
    if (!byteio_is_valid(io)) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    return BYTEIO_STATUS_OK;
}

static inline int byteio_range_valid(const byteio* io, uint64_t offset, uint64_t length)
{
    return byteio_check_range(io, offset, length) == BYTEIO_STATUS_OK;
}

static inline byteio_status byteio_read_at(
    byteio* io,
    uint64_t offset,
    void* data,
    uint64_t length)
{
    byteio_status status = byteio_check_range(io, offset, length);
    if ((status != BYTEIO_STATUS_OK) || (length == 0u)) {
        return status;
    }
    if (data == NULL) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    return io->read_at(io, offset, data, length);
}

static inline byteio_status byteio_write_at(
    byteio* io,
    uint64_t offset,
    const void* data,
    uint64_t length)
{
    byteio_status status = byteio_check_range(io, offset, length);
    if ((status != BYTEIO_STATUS_OK) || (length == 0u)) {
        return status;
    }
    if (data == NULL) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    return io->write_at(io, offset, data, length);
}

static inline byteio_status byteio_fill_range(
    byteio* io,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    byteio_status status = byteio_check_range(io, offset, length);
    if ((status != BYTEIO_STATUS_OK) || (length == 0u)) {
        return status;
    }
    return io->fill_range(io, offset, length, value);
}

static inline byteio_status byteio_flush(byteio* io)
{
    if (!byteio_is_valid(io)) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    return io->flush(io);
}

#ifdef __cplusplus
}
#endif

#endif
