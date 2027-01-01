#include <img/img_plugin.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
    #include <io.h>
#else
    #include <sys/types.h>
    #include <unistd.h>
#endif

namespace {

struct MockContext {
    std::FILE* stream = nullptr;
    std::FILE* log = nullptr;
    bool read_only = false;
};

void write_log(MockContext* context, const std::string& text)
{
    if ((context != nullptr) && (context->log != nullptr)) {
        std::fputs(text.c_str(), context->log);
        std::fflush(context->log);
    }
}

int truncate_file(std::FILE* stream, std::uint64_t size_bytes)
{
    if (std::fflush(stream) != 0) {
        return -1;
    }
#if defined(_WIN32)
    return (_chsize_s(_fileno(stream), static_cast<__int64>(size_bytes)) == 0) ? 0 : -1;
#else
    return (ftruncate(fileno(stream), static_cast<off_t>(size_bytes)) == 0) ? 0 : -1;
#endif
}

std::uint64_t file_size(std::FILE* stream)
{
    long end;

    if (std::fseek(stream, 0, SEEK_END) != 0) {
        throw std::runtime_error("seek end failed");
    }
    end = std::ftell(stream);
    if (end < 0) {
        throw std::runtime_error("tell failed");
    }
    return static_cast<std::uint64_t>(end);
}

void extend_with_zeros(std::FILE* stream, std::uint64_t old_size, std::uint64_t new_size)
{
    std::vector<unsigned char> zeros(4096U, 0U);
    std::uint64_t remaining = new_size - old_size;

    if (std::fseek(stream, static_cast<long>(old_size), SEEK_SET) != 0) {
        throw std::runtime_error("seek failed");
    }
    while (remaining > 0U) {
        const std::size_t chunk = (remaining > zeros.size())
            ? zeros.size()
            : static_cast<std::size_t>(remaining);
        if (std::fwrite(zeros.data(), 1U, chunk, stream) != chunk) {
            throw std::runtime_error("write failed");
        }
        remaining -= static_cast<std::uint64_t>(chunk);
    }
}

img_status validate_flags(std::uint32_t flags)
{
    const std::uint32_t known =
        static_cast<std::uint32_t>(IMG_OPEN_FLAG_OPEN_EXISTING |
                                   IMG_OPEN_FLAG_ALLOW_CREATE |
                                   IMG_OPEN_FLAG_MUST_CREATE |
                                   IMG_OPEN_FLAG_READ_ONLY |
                                   IMG_OPEN_FLAG_SAFE_REPAIR);

    if ((flags & ~known) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((flags & (IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_ALLOW_CREATE)) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) &&
        ((flags & IMG_OPEN_FLAG_OPEN_EXISTING) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return IMG_STATUS_OK;
}

bool file_exists(const char* path)
{
    std::FILE* stream = std::fopen(path, "rb");

    if (stream == nullptr) {
        return false;
    }
    std::fclose(stream);
    return true;
}

byteio_status cpp_read_at(MockContext* context, std::uint64_t offset, void* data, std::size_t length)
{
    try {
        if ((context == nullptr) || (context->stream == nullptr)) {
            return BYTEIO_STATUS_INVALID_STATE;
        }
        if (length == 0U) {
            return BYTEIO_STATUS_OK;
        }
        if (std::fseek(context->stream, static_cast<long>(offset), SEEK_SET) != 0) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        if (std::fread(data, 1U, length, context->stream) != length) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        return BYTEIO_STATUS_OK;
    } catch (...) {
        return BYTEIO_STATUS_IO_ERROR;
    }
}

byteio_status cpp_write_at(MockContext* context, std::uint64_t offset, const void* data, std::size_t length)
{
    try {
        if ((context == nullptr) || (context->stream == nullptr)) {
            return BYTEIO_STATUS_INVALID_STATE;
        }
        if (context->read_only) {
            return BYTEIO_STATUS_READ_ONLY;
        }
        if (length == 0U) {
            return BYTEIO_STATUS_OK;
        }
        if (std::fseek(context->stream, static_cast<long>(offset), SEEK_SET) != 0) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        if (std::fwrite(data, 1U, length, context->stream) != length) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        return BYTEIO_STATUS_OK;
    } catch (...) {
        return BYTEIO_STATUS_IO_ERROR;
    }
}

byteio_status cpp_fill_range(MockContext* context, std::uint64_t offset, std::uint64_t length, std::uint8_t value)
{
    try {
        if ((context == nullptr) || (context->stream == nullptr)) {
            return BYTEIO_STATUS_INVALID_STATE;
        }
        if (context->read_only) {
            return BYTEIO_STATUS_READ_ONLY;
        }
        std::vector<unsigned char> buffer(4096U, value);
        std::uint64_t remaining = length;

        if (length == 0U) {
            return BYTEIO_STATUS_OK;
        }
        if (std::fseek(context->stream, static_cast<long>(offset), SEEK_SET) != 0) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        while (remaining > 0U) {
            const std::size_t chunk = (remaining > buffer.size())
                ? buffer.size()
                : static_cast<std::size_t>(remaining);
            if (std::fwrite(buffer.data(), 1U, chunk, context->stream) != chunk) {
                return BYTEIO_STATUS_IO_ERROR;
            }
            remaining -= static_cast<std::uint64_t>(chunk);
        }
        return BYTEIO_STATUS_OK;
    } catch (...) {
        return BYTEIO_STATUS_IO_ERROR;
    }
}

img_status cpp_resize(img_instance* instance, std::uint64_t size_bytes)
{
    try {
        auto* context = static_cast<MockContext*>(instance->context);
        const std::uint64_t old_size = instance->io.size_bytes;

        if (context == nullptr) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        if (context->read_only) {
            return IMG_STATUS_UNSUPPORTED;
        }
        if (size_bytes == old_size) {
            return IMG_STATUS_OK;
        }
        if (size_bytes < old_size) {
            if (truncate_file(context->stream, size_bytes) != 0) {
                return IMG_STATUS_IO_ERROR;
            }
        } else {
            extend_with_zeros(context->stream, old_size, size_bytes);
        }
        instance->io.size_bytes = size_bytes;
        write_log(context, "resize " + std::to_string(size_bytes) + "\n");
        return IMG_STATUS_OK;
    } catch (...) {
        return IMG_STATUS_IO_ERROR;
    }
}

byteio_status cpp_flush_context(MockContext* context)
{
    try {
        if ((context == nullptr) || (context->stream == nullptr)) {
            return BYTEIO_STATUS_INVALID_STATE;
        }
        write_log(context, "flush\n");
        if (std::fflush(context->stream) != 0) {
            return BYTEIO_STATUS_IO_ERROR;
        }
#if defined(_WIN32)
        if (_commit(_fileno(context->stream)) != 0) {
            return BYTEIO_STATUS_IO_ERROR;
        }
#else
        if (fsync(fileno(context->stream)) != 0) {
            return BYTEIO_STATUS_IO_ERROR;
        }
#endif
        return BYTEIO_STATUS_OK;
    } catch (...) {
        return BYTEIO_STATUS_IO_ERROR;
    }
}

void cpp_close(img_instance* instance)
{
    try {
        if (instance != nullptr) {
            auto* context = static_cast<MockContext*>(instance->context);
            if (context != nullptr) {
                write_log(context, "close\n");
                if (context->log != nullptr) {
                    std::fclose(context->log);
                }
                if (context->stream != nullptr) {
                    std::fclose(context->stream);
                }
                delete context;
            }
        }
    } catch (...) {
    }
    if (instance != nullptr) {
        std::memset(instance, 0, sizeof(*instance));
    }
}

static img_status cpp_io_image_state(img_instance* instance, img_image_state* out_state)
{
    (void)instance;
    if (out_state == nullptr) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

static byteio_status BYTEIO_CALL cpp_bridge_read(
    byteio* b, uint64_t offset, void* data, uint64_t length)
{
#if SIZE_MAX < UINT64_MAX
    if (length > (uint64_t)SIZE_MAX) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#endif
    return cpp_read_at(static_cast<MockContext*>(b->context), offset, data, static_cast<std::size_t>(length));
}

static byteio_status BYTEIO_CALL cpp_bridge_write(
    byteio* b, uint64_t offset, const void* data, uint64_t length)
{
#if SIZE_MAX < UINT64_MAX
    if (length > (uint64_t)SIZE_MAX) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#endif
    return cpp_write_at(static_cast<MockContext*>(b->context), offset, data, static_cast<std::size_t>(length));
}

static byteio_status BYTEIO_CALL cpp_bridge_fill(
    byteio* b, uint64_t offset, uint64_t length, uint8_t value)
{
    return cpp_fill_range(static_cast<MockContext*>(b->context), offset, length, value);
}

static byteio_status BYTEIO_CALL cpp_bridge_flush(byteio* b)
{
    return cpp_flush_context(static_cast<MockContext*>(b->context));
}

img_status cpp_open(
    const img_open_request* request,
    img_instance* out_io,
    img_open_result* out_result)
{
    try {
        MockContext* context;
        std::FILE* stream = nullptr;
        std::uint64_t size_bytes = 0U;
        bool read_only;
        bool create_new;
        img_status status;

        if ((out_result == nullptr) ||
            (out_result->struct_size != static_cast<std::uint32_t>(sizeof(*out_result)))) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
        if ((request == nullptr) || (out_io == nullptr) ||
            (request->path == nullptr) || (request->path[0] == '\0')) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        if (std::strstr(request->path, "throwme") != nullptr) {
            throw std::runtime_error("mock cpp exception");
        }
        status = validate_flags(request->open_flags);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (((request->open_flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
            ((request->open_flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        std::memset(out_io, 0, sizeof(*out_io));
        read_only = (request->open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;
        const bool exists = file_exists(request->path);

        if ((request->open_flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) {
            if (exists) {
                return IMG_STATUS_ALREADY_EXISTS;
            }
            create_new = true;
        } else if ((request->open_flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) {
            create_new = !exists;
        } else {
            if (!exists) {
                return IMG_STATUS_NOT_FOUND;
            }
            create_new = false;
        }

        if (create_new) {
            if (read_only) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            stream = std::fopen(request->path, "wb+");
            if (stream == nullptr) {
                return IMG_STATUS_IO_ERROR;
            }
        } else {
            stream = std::fopen(request->path, read_only ? "rb" : "r+b");
            if (stream == nullptr) {
                return IMG_STATUS_IO_ERROR;
            }
            size_bytes = file_size(stream);
        }

        context = new MockContext();
        context->stream = stream;
        context->read_only = read_only;
        context->log = std::fopen((std::string(request->path) + ".mocklog").c_str(), "wb");
        write_log(context, "open\n");

        if (create_new && (request->create_size_bytes != 0U)) {
            extend_with_zeros(stream, 0U, request->create_size_bytes);
            size_bytes = request->create_size_bytes;
        } else if (!create_new && !read_only && (size_bytes == 0U) &&
                   (request->create_size_bytes != 0U) &&
                   ((request->open_flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U)) {
            extend_with_zeros(stream, 0U, request->create_size_bytes);
            size_bytes = request->create_size_bytes;
        }

        out_io->context = context;
        out_io->io.abi_version = BYTEIO_ABI_VERSION;
        out_io->io.struct_size = (uint32_t)sizeof(out_io->io);
        out_io->io.context = context;
        out_io->io.size_bytes = size_bytes;
        out_io->io.read_at = cpp_bridge_read;
        out_io->io.write_at = cpp_bridge_write;
        out_io->io.fill_range = cpp_bridge_fill;
        out_io->io.flush = cpp_bridge_flush;
        out_io->resize = cpp_resize;
        out_io->image_state = cpp_io_image_state;
        out_io->close = cpp_close;
        out_result->image_state = IMG_IMAGE_STATE_CLEAN;
        return IMG_STATUS_OK;
    } catch (...) {
        return IMG_STATUS_ABORTED;
    }
}

} // namespace

static const char* const MOCK_CPP_EXTENSIONS[] = { ".mock" };

static const img_plugin_desc MOCK_CPP_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    static_cast<std::uint32_t>(sizeof(img_plugin_desc)),
    MOCK_CPP_EXTENSIONS,
    1U,
    0U,
    cpp_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &MOCK_CPP_DESC;
}
