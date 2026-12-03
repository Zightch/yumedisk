#include "io_stdio.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN32)
    #include <windows.h>
    #include <io.h>
#else
    #include <unistd.h>
#endif

namespace {

struct StdioIoContext {
    std::FILE* file;
};

static img_status seek_file(std::FILE* file, std::uint64_t offset)
{
#if defined(_WIN32)
    if (_fseeki64(file, static_cast<__int64>(offset), SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
#else
    if (fseeko(file, static_cast<off_t>(offset), SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
#endif
    return IMG_STATUS_OK;
}

static img_status get_file_size(std::FILE* file, std::uint64_t* size_bytes)
{
#if defined(_WIN32)
    __int64 current;
    __int64 end;

    if ((file == nullptr) || (size_bytes == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    current = _ftelli64(file);
    if (current < 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (_fseeki64(file, 0, SEEK_END) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    end = _ftelli64(file);
    if (end < 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (_fseeki64(file, current, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    *size_bytes = static_cast<std::uint64_t>(end);
    return IMG_STATUS_OK;
#else
    off_t current;
    off_t end;

    if ((file == nullptr) || (size_bytes == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    current = ftello(file);
    if (current < 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fseeko(file, 0, SEEK_END) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    end = ftello(file);
    if (end < 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fseeko(file, current, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    *size_bytes = static_cast<std::uint64_t>(end);
    return IMG_STATUS_OK;
#endif
}

static img_status stdio_read_at(img_io* io, std::uint64_t offset, void* data, std::size_t length)
{
    auto* context = static_cast<StdioIoContext*>(io->context);

    if ((io == nullptr) || (context == nullptr) || (context->file == nullptr) || (data == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (seek_file(context->file, offset) != IMG_STATUS_OK) {
        return IMG_STATUS_IO_ERROR;
    }
    if ((length != 0U) && (std::fread(data, 1U, length, context->file) != length)) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status stdio_write_at(img_io* io, std::uint64_t offset, const void* data, std::size_t length)
{
    auto* context = static_cast<StdioIoContext*>(io->context);

    if ((io == nullptr) || (context == nullptr) || (context->file == nullptr) || (data == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (seek_file(context->file, offset) != IMG_STATUS_OK) {
        return IMG_STATUS_IO_ERROR;
    }
    if ((length != 0U) && (std::fwrite(data, 1U, length, context->file) != length)) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status stdio_fill_range(img_io* io, std::uint64_t offset, std::uint64_t length, std::uint8_t value)
{
    auto* context = static_cast<StdioIoContext*>(io->context);
    std::vector<std::uint8_t> block;
    std::uint64_t remaining = length;
    std::uint64_t current_offset = offset;

    if ((io == nullptr) || (context == nullptr) || (context->file == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    block.assign(64U * 1024U, value);
    while (remaining > 0U) {
        std::size_t chunk = block.size();
        if (static_cast<std::uint64_t>(chunk) > remaining) {
            chunk = static_cast<std::size_t>(remaining);
        }
        if (seek_file(context->file, current_offset) != IMG_STATUS_OK) {
            return IMG_STATUS_IO_ERROR;
        }
        if ((chunk != 0U) && (std::fwrite(block.data(), 1U, chunk, context->file) != chunk)) {
            return IMG_STATUS_IO_ERROR;
        }
        current_offset += static_cast<std::uint64_t>(chunk);
        remaining -= static_cast<std::uint64_t>(chunk);
    }
    return IMG_STATUS_OK;
}

static img_status stdio_resize(img_io* io, std::uint64_t size_bytes)
{
    auto* context = static_cast<StdioIoContext*>(io->context);

    if ((io == nullptr) || (context == nullptr) || (context->file == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    std::fflush(context->file);
#if defined(_WIN32)
    if (_chsize_s(_fileno(context->file), size_bytes) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
#else
    if (ftruncate(fileno(context->file), static_cast<off_t>(size_bytes)) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
#endif
    io->size_bytes = size_bytes;
    return IMG_STATUS_OK;
}

static img_status stdio_flush(img_io* io)
{
    auto* context = static_cast<StdioIoContext*>(io->context);

    if ((io == nullptr) || (context == nullptr) || (context->file == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (std::fflush(context->file) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    /* img_io_flush is a persistence barrier: flushing the C library buffer
     * is not enough for crash safety, the data has to reach the media. */
#if defined(_WIN32)
    {
        intptr_t handle = _get_osfhandle(_fileno(context->file));

        if (handle == -1) {
            return IMG_STATUS_IO_ERROR;
        }
        if (FlushFileBuffers(reinterpret_cast<HANDLE>(handle)) == 0) {
            return IMG_STATUS_IO_ERROR;
        }
    }
#else
    if (fsync(fileno(context->file)) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
#endif
    return IMG_STATUS_OK;
}

static void stdio_close(img_io* io)
{
    auto* context = (io != nullptr) ? static_cast<StdioIoContext*>(io->context) : nullptr;

    if (context != nullptr) {
        if (context->file != nullptr) {
            std::fflush(context->file);
            std::fclose(context->file);
            context->file = nullptr;
        }
        std::free(context);
    }
    if (io != nullptr) {
        std::memset(io, 0, sizeof(*io));
    }
}

} // namespace

img_status imgfmt_test_stdio_open(const char* path, img_io* io)
{
    std::FILE* file;
    StdioIoContext* context;
    std::uint64_t size_bytes = 0;
    img_status status;

    if ((path == nullptr) || (path[0] == '\0') || (io == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    file = std::fopen(path, "r+b");
    if (file == nullptr) {
        return IMG_STATUS_NOT_FOUND;
    }

    context = static_cast<StdioIoContext*>(std::calloc(1U, sizeof(*context)));
    if (context == nullptr) {
        std::fclose(file);
        return IMG_STATUS_NO_MEMORY;
    }
    context->file = file;

    status = get_file_size(file, &size_bytes);
    if (status != IMG_STATUS_OK) {
        std::fclose(file);
        std::free(context);
        return status;
    }

    std::memset(io, 0, sizeof(*io));
    io->context = context;
    io->size_bytes = size_bytes;
    io->read_at = stdio_read_at;
    io->write_at = stdio_write_at;
    io->fill_range = stdio_fill_range;
    io->resize = stdio_resize;
    io->flush = stdio_flush;
    io->close = stdio_close;
    return IMG_STATUS_OK;
}

img_status imgfmt_test_stdio_open_or_create_empty(const char* path, img_io* io)
{
    img_status status;

    status = imgfmt_test_stdio_open(path, io);
    if (status == IMG_STATUS_OK) {
        return IMG_STATUS_OK;
    }
    if (status != IMG_STATUS_NOT_FOUND) {
        return status;
    }

    {
        std::FILE* file = std::fopen(path, "wb+");
        StdioIoContext* context;

        if (file == nullptr) {
            return IMG_STATUS_IO_ERROR;
        }
        context = static_cast<StdioIoContext*>(std::calloc(1U, sizeof(*context)));
        if (context == nullptr) {
            std::fclose(file);
            return IMG_STATUS_NO_MEMORY;
        }
        context->file = file;

        std::memset(io, 0, sizeof(*io));
        io->context = context;
        io->size_bytes = 0U;
        io->read_at = stdio_read_at;
        io->write_at = stdio_write_at;
        io->fill_range = stdio_fill_range;
        io->resize = stdio_resize;
        io->flush = stdio_flush;
        io->close = stdio_close;
        return IMG_STATUS_OK;
    }
}
