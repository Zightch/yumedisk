#include <img/img_plugin.h>

#include "../../formats/common/plugin_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <io.h>
#else
    #include <sys/types.h>
    #include <unistd.h>
#endif

typedef struct mock_context {
    img_plugin_lock lock;
    FILE* stream;
    FILE* log;
    int read_only;
    struct mock_context* redirect;
    struct mock_context* alias;
} mock_context;

#if UINTPTR_MAX == UINT64_MAX
_Static_assert(sizeof(img_instance) == 88U, "ABI 2 img_instance size");
_Static_assert(offsetof(img_instance, context) == 0U, "context offset");
_Static_assert(offsetof(img_instance, io) == 8U, "io offset");
_Static_assert(offsetof(img_instance, resize) == 64U, "resize offset");
_Static_assert(offsetof(img_instance, image_state) == 72U, "image_state offset");
_Static_assert(offsetof(img_instance, close) == 80U, "close offset");
#endif

static int mock_truncate(FILE* stream, uint64_t size_bytes)
{
    if (fflush(stream) != 0) {
        return -1;
    }
#if defined(_WIN32)
    return (_chsize_s(_fileno(stream), (__int64)size_bytes) == 0) ? 0 : -1;
#else
    return (ftruncate(fileno(stream), (off_t)size_bytes) == 0) ? 0 : -1;
#endif
}

static int mock_file_size(FILE* stream, uint64_t* size_bytes)
{
    long end;

    if (fseek(stream, 0, SEEK_END) != 0) {
        return -1;
    }
    end = ftell(stream);
    if (end < 0) {
        return -1;
    }
    *size_bytes = (uint64_t)end;
    return 0;
}

static char* mock_log_path(const char* path)
{
    size_t length = strlen(path);
    char* result = (char*)malloc(length + 9U);

    if (result == NULL) {
        return NULL;
    }
    memcpy(result, path, length);
    memcpy(result + length, ".mocklog", 9U);
    return result;
}

static void mock_write_log(mock_context* context, const char* text)
{
    if ((context != NULL) && (context->log != NULL)) {
        fputs(text, context->log);
        fflush(context->log);
    }
}

static img_status mock_validate_flags(uint32_t flags)
{
    uint32_t known = (uint32_t)(IMG_OPEN_FLAG_OPEN_EXISTING |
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

static int mock_file_exists(const char* path)
{
    FILE* stream = fopen(path, "rb");

    if (stream == NULL) {
        return 0;
    }
    fclose(stream);
    return 1;
}

static img_status mock_extend_with_zeros(FILE* stream, uint64_t old_size, uint64_t new_size)
{
    unsigned char zeros[4096];
    uint64_t remaining = new_size - old_size;

    memset(zeros, 0, sizeof(zeros));
    if (fseek(stream, (long)old_size, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(zeros)) ? sizeof(zeros) : (size_t)remaining;

        if (fwrite(zeros, 1U, chunk, stream) != chunk) {
            return IMG_STATUS_IO_ERROR;
        }
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

static byteio_status mock_read_at(mock_context* context, uint64_t offset, void* data, size_t length)
{
    if ((context == NULL) || (context->stream == NULL)) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (fseek(context->stream, (long)offset, SEEK_SET) != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, context->stream) != length) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    return BYTEIO_STATUS_OK;
}

static byteio_status mock_write_at(mock_context* context, uint64_t offset, const void* data, size_t length)
{
    if ((context == NULL) || (context->stream == NULL)) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if (context->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (fseek(context->stream, (long)offset, SEEK_SET) != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, context->stream) != length) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    return BYTEIO_STATUS_OK;
}

static byteio_status mock_fill_range(mock_context* context, uint64_t offset, uint64_t length, uint8_t value)
{
    unsigned char buffer[4096];
    uint64_t remaining = length;

    if ((context == NULL) || (context->stream == NULL)) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if (context->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (fseek(context->stream, (long)offset, SEEK_SET) != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    memset(buffer, (int)value, sizeof(buffer));
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(buffer)) ? sizeof(buffer) : (size_t)remaining;

        if (fwrite(buffer, 1U, chunk, context->stream) != chunk) {
            return BYTEIO_STATUS_IO_ERROR;
        }
        remaining -= (uint64_t)chunk;
    }
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL mock_bridge_read_alt(
    byteio* b, uint64_t offset, void* data, uint64_t length);

static img_status mock_resize(img_instance* instance, uint64_t size_bytes)
{
    mock_context* context = (mock_context*)instance->context;
    uint64_t old_size = instance->io.size_bytes;
    char line[64];
    mock_context* alias;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (size_bytes == old_size) {
        return IMG_STATUS_OK;
    }
    if (size_bytes < old_size) {
        if (mock_truncate(context->stream, size_bytes) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
    } else {
        img_status status = mock_extend_with_zeros(context->stream, old_size, size_bytes);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    instance->io.size_bytes = size_bytes;
    (void)snprintf(line, sizeof(line), "resize %llu\n", (unsigned long long)size_bytes);
    mock_write_log(context, line);
    alias = (mock_context*)calloc(1U, sizeof(*alias));
    if (alias != NULL) {
        alias->redirect = context;
        context->alias = alias;
        instance->io.context = alias;
        instance->io.read_at = mock_bridge_read_alt;
    }
    return IMG_STATUS_OK;
}

static byteio_status mock_flush_context(mock_context* context)
{
    if (context == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    mock_write_log(context, "flush\n");
    if (context->read_only != 0) {
        return BYTEIO_STATUS_OK;
    }
    if (fflush(context->stream) != 0) {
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
}

static void mock_close(img_instance* instance)
{
    mock_context* context;

    if (instance == NULL) {
        return;
    }
    context = (mock_context*)instance->context;
    if (context != NULL) {
        mock_write_log(context, "close\n");
        if (context->log != NULL) {
            fclose(context->log);
        }
        if (context->stream != NULL) {
            fclose(context->stream);
        }
        free(context->alias);
        free(context);
    }
    memset(instance, 0, sizeof(*instance));
}

static img_status mock_io_image_state(img_instance* instance, img_image_state* out_state)
{
    (void)instance;
    if (out_state == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

static mock_context* mock_context_for(byteio* b)
{
    mock_context* context = (mock_context*)b->context;
    if ((context != NULL) && (context->redirect != NULL)) {
        context = context->redirect;
    }
    return context;
}

static byteio_status BYTEIO_CALL mock_bridge_read_alt(
    byteio* b, uint64_t offset, void* data, uint64_t length)
{
    mock_context* raw = (mock_context*)b->context;
    mock_context* context;

    if ((raw == NULL) || (raw->redirect == NULL)) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    context = raw->redirect;
    img_plugin_lock_acquire(&context->lock);
    mock_write_log(context, "alt-read\n");
#if SIZE_MAX < UINT64_MAX
    if (length > (uint64_t)SIZE_MAX) {
        img_plugin_lock_release(&context->lock);
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#endif
    {
        byteio_status status = mock_read_at(context, offset, data, (size_t)length);
        img_plugin_lock_release(&context->lock);
        return status;
    }
}

static byteio_status BYTEIO_CALL mock_bridge_read(
    byteio* b, uint64_t offset, void* data, uint64_t length)
{
    mock_context* context = mock_context_for(b);
    byteio_status status;
#if SIZE_MAX < UINT64_MAX
    if (length > (uint64_t)SIZE_MAX) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#endif
    if (context == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    img_plugin_lock_acquire(&context->lock);
    status = mock_read_at(context, offset, data, (size_t)length);
    img_plugin_lock_release(&context->lock);
    return status;
}

static byteio_status BYTEIO_CALL mock_bridge_write(
    byteio* b, uint64_t offset, const void* data, uint64_t length)
{
    mock_context* context = mock_context_for(b);
    byteio_status status;
#if SIZE_MAX < UINT64_MAX
    if (length > (uint64_t)SIZE_MAX) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#endif
    if (context == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    img_plugin_lock_acquire(&context->lock);
    status = mock_write_at(context, offset, data, (size_t)length);
    img_plugin_lock_release(&context->lock);
    return status;
}

static byteio_status BYTEIO_CALL mock_bridge_fill(
    byteio* b, uint64_t offset, uint64_t length, uint8_t value)
{
    mock_context* context = mock_context_for(b);
    byteio_status status;
    if (context == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    img_plugin_lock_acquire(&context->lock);
    status = mock_fill_range(context, offset, length, value);
    img_plugin_lock_release(&context->lock);
    return status;
}

static byteio_status BYTEIO_CALL mock_bridge_flush(byteio* b)
{
    mock_context* context = mock_context_for(b);
    byteio_status status;
    if (context == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    img_plugin_lock_acquire(&context->lock);
    status = mock_flush_context(context);
    img_plugin_lock_release(&context->lock);
    return status;
}

static img_status mock_open(
    const img_open_request* request,
    img_instance* out_io,
    img_open_result* out_result)
{
    mock_context* context;
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    int exists;
    int read_only;
    int create_new;
    char* log_path;
    img_status status;

    if ((out_result == NULL) || (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if ((request == NULL) || (out_io == NULL) ||
        (request->path == NULL) || (request->path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = mock_validate_flags(request->open_flags);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (((request->open_flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((request->open_flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    memset(out_io, 0, sizeof(*out_io));
    read_only = (request->open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;
    exists = mock_file_exists(request->path);

    if ((request->open_flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) {
        if (exists != 0) {
            return IMG_STATUS_ALREADY_EXISTS;
        }
        create_new = 1;
    } else if ((request->open_flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) {
        create_new = (exists == 0) ? 1 : 0;
    } else {
        if (exists == 0) {
            return IMG_STATUS_NOT_FOUND;
        }
        create_new = 0;
    }

    if (create_new != 0) {
        if (read_only != 0) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        stream = fopen(request->path, "wb+");
        if (stream == NULL) {
            return IMG_STATUS_IO_ERROR;
        }
    } else {
        stream = fopen(request->path, read_only ? "rb" : "r+b");
        if (stream == NULL) {
            return IMG_STATUS_IO_ERROR;
        }
        if (mock_file_size(stream, &size_bytes) != 0) {
            fclose(stream);
            return IMG_STATUS_IO_ERROR;
        }
    }

    context = (mock_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    img_plugin_lock_init(&context->lock);
    context->stream = stream;
    context->read_only = read_only;
    log_path = mock_log_path(request->path);
    if (log_path != NULL) {
        context->log = fopen(log_path, "wb");
        free(log_path);
    }
    mock_write_log(context, "open\n");

    if ((create_new != 0) && (request->create_size_bytes != 0U)) {
        status = mock_extend_with_zeros(stream, 0U, request->create_size_bytes);
        if (status != IMG_STATUS_OK) {
            fclose(stream);
            if (context->log != NULL) {
                fclose(context->log);
            }
            free(context);
            return status;
        }
        size_bytes = request->create_size_bytes;
    } else if ((create_new == 0) && (read_only == 0) &&
               (size_bytes == 0U) && (request->create_size_bytes != 0U) &&
               ((request->open_flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U)) {
        status = mock_extend_with_zeros(stream, 0U, request->create_size_bytes);
        if (status != IMG_STATUS_OK) {
            fclose(stream);
            if (context->log != NULL) {
                fclose(context->log);
            }
            free(context);
            return status;
        }
        size_bytes = request->create_size_bytes;
    }

    out_io->context = context;
    out_io->io.abi_version = BYTEIO_ABI_VERSION;
    out_io->io.struct_size = (uint32_t)sizeof(out_io->io);
    out_io->io.context = context;
    out_io->io.size_bytes = size_bytes;
    out_io->io.read_at = mock_bridge_read;
    out_io->io.write_at = mock_bridge_write;
    out_io->io.fill_range = mock_bridge_fill;
    out_io->io.flush = mock_bridge_flush;
    out_io->resize = mock_resize;
    out_io->image_state = mock_io_image_state;
    out_io->close = mock_close;
    out_result->image_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

#if defined(MOCK_NO_EXTENSIONS)
static const img_plugin_desc MOCK_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    NULL,
    0U,
    0U,
    mock_open
};
#else
static const char* const MOCK_EXTENSIONS[] = { ".mock" };

static const img_plugin_desc MOCK_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    MOCK_EXTENSIONS,
    1U,
    0U,
    mock_open
};
#endif

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &MOCK_DESC;
}
