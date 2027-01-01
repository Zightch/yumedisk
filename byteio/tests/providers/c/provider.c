#include "../../component.h"

#include <stdlib.h>
#include <string.h>

typedef struct memory_provider {
    uint64_t size_bytes;
    uint32_t flags;
    uint8_t* data;
} memory_provider;

static byteio_status BYTEIO_CALL memory_read(
    byteio* io,
    uint64_t offset,
    void* buffer,
    uint64_t length)
{
    memory_provider* provider;

    if (!byteio_is_valid(io)) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    if (length == 0u) {
        return BYTEIO_STATUS_OK;
    }
    if (buffer == NULL) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    provider = (memory_provider*)io->context;
    if (provider == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_FAIL_READ) != 0u) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_SHORT_READ) != 0u && length > 1u) {
        ((uint8_t*)buffer)[0] = provider->data[offset];
        return BYTEIO_STATUS_IO_ERROR;
    }
    memcpy(buffer, provider->data + offset, (size_t)length);
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL memory_write(
    byteio* io,
    uint64_t offset,
    const void* data,
    uint64_t length)
{
    memory_provider* provider;

    if (!byteio_is_valid(io)) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    if (length == 0u) {
        return BYTEIO_STATUS_OK;
    }
    if (data == NULL) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    provider = (memory_provider*)io->context;
    if (provider == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_READ_ONLY) != 0u) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_FAIL_WRITE) != 0u) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_SHORT_WRITE) != 0u && length > 1u) {
        provider->data[offset] = ((const uint8_t*)data)[0];
        return BYTEIO_STATUS_IO_ERROR;
    }
    memcpy(provider->data + offset, data, (size_t)length);
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL memory_fill(
    byteio* io,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    memory_provider* provider;

    if (!byteio_is_valid(io)) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    if (length == 0u) {
        return BYTEIO_STATUS_OK;
    }
    provider = (memory_provider*)io->context;
    if (provider == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_READ_ONLY) != 0u) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_FAIL_FILL) != 0u) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    memset(provider->data + offset, (int)value, (size_t)length);
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL memory_flush(byteio* io)
{
    memory_provider* provider;

    if (!byteio_is_valid(io)) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    provider = (memory_provider*)io->context;
    if (provider == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if ((provider->flags & BYTEIO_TEST_FLAG_FAIL_FLUSH) != 0u) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    return BYTEIO_STATUS_OK;
}

BYTEIO_EXPORT byteio* BYTEIO_CALL byteio_test_provider_create(
    uint64_t size_bytes,
    uint32_t flags)
{
    memory_provider* provider;
    byteio* io;

    if (size_bytes > (uint64_t)0x7fffffffULL) {
        return NULL;
    }
    provider = (memory_provider*)calloc(1u, sizeof(*provider));
    io = (byteio*)calloc(1u, sizeof(*io));
    if ((provider == NULL) || (io == NULL)) {
        free(provider);
        free(io);
        return NULL;
    }
    provider->data = (uint8_t*)calloc(1u, (size_t)(size_bytes == 0u ? 1u : size_bytes));
    if (provider->data == NULL) {
        free(provider);
        free(io);
        return NULL;
    }
    provider->size_bytes = size_bytes;
    provider->flags = flags;
    io->abi_version = BYTEIO_ABI_VERSION;
    io->struct_size = (uint32_t)sizeof(*io);
    io->context = provider;
    io->size_bytes = size_bytes;
    io->read_at = memory_read;
    io->write_at = memory_write;
    io->fill_range = memory_fill;
    io->flush = memory_flush;
    return io;
}

BYTEIO_EXPORT void BYTEIO_CALL byteio_test_provider_destroy(byteio* io)
{
    memory_provider* provider;

    if (io == NULL) {
        return;
    }
    provider = (memory_provider*)io->context;
    if (provider != NULL) {
        free(provider->data);
        free(provider);
    }
    memset(io, 0, sizeof(*io));
    free(io);
}
