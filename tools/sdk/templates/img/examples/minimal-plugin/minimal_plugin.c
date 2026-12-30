/*
 * Minimal yumedisk image format plugin: fixed-capacity flat single file.
 *
 * File layout (little-endian):
 *   0..7    magic "YUMEDEX\0"
 *   8..11   format version (1)
 *   12..15  header size (512)
 *   16..23  logical capacity in bytes
 *   24..31  data offset (512)
 *   32..511 reserved, zero
 *   data    logical disk bytes [0, capacity)
 *
 * The plugin uses only the public img SDK headers and the C standard library
 * plus minimal OS calls for UTF-8 paths and durable flush.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)
#define _FILE_OFFSET_BITS 64
#endif

#include <img/img_plugin.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#define YDEX_HEADER_SIZE 512u
#define YDEX_DATA_OFFSET 512u
#define YDEX_VERSION 1u
#define YDEX_MAX_CAPACITY (UINT64_C(1) << 40)
#define YDEX_SUPPORTED_SECTOR_SIZE 512u
#define YDEX_COPY_CHUNK 65536u

static const uint8_t YDEX_MAGIC[8] = {'Y', 'U', 'M', 'E', 'D', 'E', 'X', '\0'};

typedef struct ydex_context {
    FILE* stream;
    uint64_t capacity;
    int read_only;
} ydex_context;

static void ydex_store_u32(uint8_t* out, uint32_t value)
{
    out[0] = (uint8_t)(value & 0xffu);
    out[1] = (uint8_t)((value >> 8) & 0xffu);
    out[2] = (uint8_t)((value >> 16) & 0xffu);
    out[3] = (uint8_t)((value >> 24) & 0xffu);
}

static void ydex_store_u64(uint8_t* out, uint64_t value)
{
    uint32_t index;

    for (index = 0U; index < 8U; ++index) {
        out[index] = (uint8_t)((value >> (index * 8U)) & 0xffu);
    }
}

static uint32_t ydex_load_u32(const uint8_t* in)
{
    return (uint32_t)in[0] |
        ((uint32_t)in[1] << 8) |
        ((uint32_t)in[2] << 16) |
        ((uint32_t)in[3] << 24);
}

static uint64_t ydex_load_u64(const uint8_t* in)
{
    uint64_t value = 0U;
    uint32_t index;

    for (index = 0U; index < 8U; ++index) {
        value |= (uint64_t)in[index] << (index * 8U);
    }
    return value;
}

static img_status ydex_seek(FILE* stream, uint64_t offset)
{
#if defined(_WIN32)
    return (_fseeki64(stream, (__int64)offset, SEEK_SET) == 0)
        ? IMG_STATUS_OK
        : IMG_STATUS_IO_ERROR;
#else
    return (fseeko(stream, (off_t)offset, SEEK_SET) == 0)
        ? IMG_STATUS_OK
        : IMG_STATUS_IO_ERROR;
#endif
}

static img_status ydex_file_size(FILE* stream, uint64_t* out_size)
{
#if defined(_WIN32)
    __int64 position;

    if (_fseeki64(stream, 0, SEEK_END) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    position = _ftelli64(stream);
    if (position < 0) {
        return IMG_STATUS_IO_ERROR;
    }
    *out_size = (uint64_t)position;
#else
    off_t position;

    if (fseeko(stream, 0, SEEK_END) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    position = ftello(stream);
    if (position < 0) {
        return IMG_STATUS_IO_ERROR;
    }
    *out_size = (uint64_t)position;
#endif
    return IMG_STATUS_OK;
}

static img_status ydex_truncate(FILE* stream, uint64_t size)
{
#if defined(_WIN32)
    return (_chsize_s(_fileno(stream), (__int64)size) == 0)
        ? IMG_STATUS_OK
        : IMG_STATUS_IO_ERROR;
#else
    return (ftruncate(fileno(stream), (off_t)size) == 0)
        ? IMG_STATUS_OK
        : IMG_STATUS_IO_ERROR;
#endif
}

static img_status ydex_sync(FILE* stream)
{
#if defined(_WIN32)
    return (_commit(_fileno(stream)) == 0) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
#else
    return (fsync(fileno(stream)) == 0) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
#endif
}

static img_status ydex_map_open_error(int error_code, int creating)
{
    if (creating && (error_code == EEXIST)) {
        return IMG_STATUS_ALREADY_EXISTS;
    }
    if (error_code == ENOENT) {
        return IMG_STATUS_NOT_FOUND;
    }
    return IMG_STATUS_IO_ERROR;
}

#if defined(_WIN32)
static img_status ydex_utf8_to_wide(const char* path, wchar_t** out_wide)
{
    int length;
    wchar_t* wide;

    *out_wide = NULL;
    length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (length <= 0) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    wide = (wchar_t*)malloc((size_t)length * sizeof(wchar_t));
    if (wide == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, length) <= 0) {
        free(wide);
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_wide = wide;
    return IMG_STATUS_OK;
}
#endif

static img_status ydex_open_stream(
    const char* path,
    int read_only,
    int create_exclusive,
    FILE** out_stream)
{
    int saved_error;
    FILE* stream;

    *out_stream = NULL;

#if defined(_WIN32)
    {
        wchar_t* wide = NULL;
        int fd;
        img_status status = ydex_utf8_to_wide(path, &wide);
        const char* mode;

        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (create_exclusive != 0) {
            fd = _wopen(
                wide,
                _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY,
                _S_IREAD | _S_IWRITE);
        } else if (read_only != 0) {
            fd = _wopen(wide, _O_RDONLY | _O_BINARY);
        } else {
            fd = _wopen(wide, _O_RDWR | _O_BINARY);
        }
        saved_error = errno;
        free(wide);
        if (fd < 0) {
            return ydex_map_open_error(saved_error, create_exclusive);
        }
        mode = (read_only != 0) ? "rb" : "r+b";
        stream = _fdopen(fd, mode);
        if (stream == NULL) {
            saved_error = errno;
            (void)_close(fd);
            return ydex_map_open_error(saved_error, 0);
        }
        *out_stream = stream;
        return IMG_STATUS_OK;
    }
#else
    {
        int flags;
        int fd;

        if (create_exclusive != 0) {
            flags = O_RDWR | O_CREAT | O_EXCL;
        } else if (read_only != 0) {
            flags = O_RDONLY;
        } else {
            flags = O_RDWR;
        }
        fd = open(path, flags, 0666);
        if (fd < 0) {
            return ydex_map_open_error(errno, create_exclusive);
        }
        stream = fdopen(fd, (read_only != 0) ? "rb" : "r+b");
        if (stream == NULL) {
            saved_error = errno;
            (void)close(fd);
            return ydex_map_open_error(saved_error, 0);
        }
        *out_stream = stream;
        return IMG_STATUS_OK;
    }
#endif
}

static void ydex_remove_created_file(const char* path)
{
#if defined(_WIN32)
    wchar_t* wide = NULL;

    if (ydex_utf8_to_wide(path, &wide) == IMG_STATUS_OK) {
        (void)DeleteFileW(wide);
        free(wide);
    }
#else
    (void)unlink(path);
#endif
}

static img_status ydex_create_new(
    const char* path,
    uint64_t capacity,
    FILE** out_stream)
{
    uint8_t header[YDEX_HEADER_SIZE];
    uint64_t total_size;
    FILE* stream = NULL;
    img_status status;

    *out_stream = NULL;
    if ((capacity == 0U) || (capacity > YDEX_MAX_CAPACITY)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    total_size = (uint64_t)YDEX_HEADER_SIZE + capacity;

    status = ydex_open_stream(path, 0, 1, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    memset(header, 0, sizeof(header));
    memcpy(header, YDEX_MAGIC, sizeof(YDEX_MAGIC));
    ydex_store_u32(header + 8, YDEX_VERSION);
    ydex_store_u32(header + 12, YDEX_HEADER_SIZE);
    ydex_store_u64(header + 16, capacity);
    ydex_store_u64(header + 24, YDEX_DATA_OFFSET);

    if ((fwrite(header, 1U, sizeof(header), stream) != sizeof(header)) ||
        (fflush(stream) != 0) ||
        (ydex_truncate(stream, total_size) != IMG_STATUS_OK) ||
        (ydex_sync(stream) != IMG_STATUS_OK)) {
        (void)fclose(stream);
        ydex_remove_created_file(path);
        return IMG_STATUS_IO_ERROR;
    }

    *out_stream = stream;
    return IMG_STATUS_OK;
}

static img_status ydex_open_existing(
    const char* path,
    int read_only,
    FILE** out_stream,
    uint64_t* out_capacity)
{
    uint8_t header[YDEX_HEADER_SIZE];
    uint64_t capacity;
    uint64_t file_size;
    FILE* stream = NULL;
    img_status status;

    *out_stream = NULL;
    *out_capacity = 0U;

    status = ydex_open_stream(path, read_only, 0, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (fread(header, 1U, sizeof(header), stream) != sizeof(header)) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (memcmp(header, YDEX_MAGIC, sizeof(YDEX_MAGIC)) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((ydex_load_u32(header + 8) != YDEX_VERSION) ||
        (ydex_load_u32(header + 12) != YDEX_HEADER_SIZE) ||
        (ydex_load_u64(header + 24) != YDEX_DATA_OFFSET)) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    capacity = ydex_load_u64(header + 16);
    if ((capacity == 0U) || (capacity > YDEX_MAX_CAPACITY)) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = ydex_file_size(stream, &file_size);
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }
    if (file_size != (uint64_t)YDEX_HEADER_SIZE + capacity) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *out_stream = stream;
    *out_capacity = capacity;
    return IMG_STATUS_OK;
}

static img_status ydex_io_read_at(
    img_io* io,
    uint64_t offset,
    void* data,
    size_t length)
{
    ydex_context* context;
    img_status status;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (ydex_context*)io->context;
    if ((context->stream == NULL) ||
        (offset > context->capacity) ||
        ((uint64_t)length > (context->capacity - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    status = ydex_seek(context->stream, (uint64_t)YDEX_DATA_OFFSET + offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (fread(data, 1U, length, context->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status ydex_io_write_at(
    img_io* io,
    uint64_t offset,
    const void* data,
    size_t length)
{
    ydex_context* context;
    img_status status;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (ydex_context*)io->context;
    if ((context->stream == NULL) ||
        (offset > context->capacity) ||
        ((uint64_t)length > (context->capacity - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    status = ydex_seek(context->stream, (uint64_t)YDEX_DATA_OFFSET + offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (fwrite(data, 1U, length, context->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status ydex_io_fill_range(
    img_io* io,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    ydex_context* context;
    uint8_t buffer[YDEX_COPY_CHUNK];
    uint64_t remaining;
    img_status status;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (ydex_context*)io->context;
    if ((context->stream == NULL) ||
        (offset > context->capacity) ||
        (length > (context->capacity - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    status = ydex_seek(context->stream, (uint64_t)YDEX_DATA_OFFSET + offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    memset(buffer, (int)value, sizeof(buffer));
    remaining = length;
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(buffer))
            ? sizeof(buffer)
            : (size_t)remaining;

        if (fwrite(buffer, 1U, chunk, context->stream) != chunk) {
            return IMG_STATUS_IO_ERROR;
        }
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

static img_status ydex_io_resize(img_io* io, uint64_t size_bytes)
{
    (void)io;
    (void)size_bytes;
    /* Fixed-capacity flat format: resizing is not supported. */
    return IMG_STATUS_UNSUPPORTED;
}

static img_status ydex_io_flush(img_io* io)
{
    ydex_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (ydex_context*)io->context;
    if (context->stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_OK;
    }
    if (fflush(context->stream) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    return ydex_sync(context->stream);
}

static void ydex_io_close(img_io* io)
{
    ydex_context* context;

    if (io == NULL) {
        return;
    }
    context = (ydex_context*)io->context;
    if (context != NULL) {
        if (context->stream != NULL) {
            (void)fclose(context->stream);
            context->stream = NULL;
        }
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

static img_status ydex_plugin_open(
    const img_open_request* request,
    img_io* out_io,
    img_open_result* out_result)
{
    const uint32_t known_flags =
        IMG_OPEN_FLAG_OPEN_EXISTING |
        IMG_OPEN_FLAG_ALLOW_CREATE |
        IMG_OPEN_FLAG_MUST_CREATE |
        IMG_OPEN_FLAG_READ_ONLY |
        IMG_OPEN_FLAG_SAFE_REPAIR;
    uint32_t flags;
    int read_only;
    FILE* stream = NULL;
    uint64_t capacity = 0U;
    ydex_context* context;
    img_status status;

    if ((out_result == NULL) ||
        (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if ((request == NULL) || (out_io == NULL) ||
        (request->path == NULL) || (request->path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));

    flags = request->open_flags;
    if ((flags & ~known_flags) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((flags & (IMG_OPEN_FLAG_OPEN_EXISTING |
                   IMG_OPEN_FLAG_ALLOW_CREATE |
                   IMG_OPEN_FLAG_READ_ONLY)) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (((flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) &&
        ((flags & IMG_OPEN_FLAG_OPEN_EXISTING) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((request->reserved != NULL) || (request->reserved_size != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((request->sector_size != 0U) &&
        (request->sector_size != YDEX_SUPPORTED_SECTOR_SIZE)) {
        return IMG_STATUS_UNSUPPORTED;
    }

    read_only = ((flags & IMG_OPEN_FLAG_READ_ONLY) != 0U) ? 1 : 0;

    if ((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) {
        status = ydex_create_new(request->path, request->create_size_bytes, &stream);
        if (status == IMG_STATUS_OK) {
            capacity = request->create_size_bytes;
        }
    } else if ((flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) {
        status = ydex_open_existing(request->path, read_only, &stream, &capacity);
        if (status == IMG_STATUS_NOT_FOUND) {
            if (read_only != 0) {
                status = IMG_STATUS_UNSUPPORTED;
            } else {
                status = ydex_create_new(
                    request->path, request->create_size_bytes, &stream);
                if (status == IMG_STATUS_OK) {
                    capacity = request->create_size_bytes;
                } else if (status == IMG_STATUS_ALREADY_EXISTS) {
                    /* Another writer created the file between the two opens. */
                    status = ydex_open_existing(request->path, 0, &stream, &capacity);
                }
            }
        }
    } else {
        status = ydex_open_existing(request->path, read_only, &stream, &capacity);
    }

    if (status != IMG_STATUS_OK) {
        if (status == IMG_STATUS_LAYOUT_ERROR) {
            out_result->image_state = IMG_IMAGE_STATE_UNREPAIRABLE;
        }
        return status;
    }

    context = (ydex_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    context->stream = stream;
    context->capacity = capacity;
    context->read_only = read_only;

    out_io->context = context;
    out_io->size_bytes = capacity;
    out_io->read_at = ydex_io_read_at;
    out_io->write_at = ydex_io_write_at;
    out_io->fill_range = ydex_io_fill_range;
    out_io->resize = ydex_io_resize;
    out_io->flush = ydex_io_flush;
    out_io->close = ydex_io_close;
    out_result->image_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

static const char* const YDEX_EXTENSIONS[] = {".ydex"};

static const img_plugin_desc YDEX_PLUGIN_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    YDEX_EXTENSIONS,
    1U,
    0U,
    ydex_plugin_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &YDEX_PLUGIN_DESC;
}
