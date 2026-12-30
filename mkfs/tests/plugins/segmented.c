#include <img/img_plugin.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct segmented_context {
    FILE* parent;
    FILE* part0;
    FILE* part1;
    uint64_t size_bytes;
    uint64_t half_bytes;
    int read_only;
} segmented_context;

static char* append_suffix(const char* path, const char* suffix)
{
    size_t path_length = strlen(path);
    size_t suffix_length = strlen(suffix);
    char* result = (char*)malloc(path_length + suffix_length + 1U);

    if (result == NULL) {
        return NULL;
    }
    memcpy(result, path, path_length);
    memcpy(result + path_length, suffix, suffix_length + 1U);
    return result;
}

static int query_size(FILE* stream, uint64_t* size_bytes)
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

static void segmented_close(img_io* io)
{
    segmented_context* context = (segmented_context*)io->context;

    if (context != NULL) {
        if (context->parent != NULL) {
            fclose(context->parent);
        }
        if (context->part0 != NULL) {
            fclose(context->part0);
        }
        if (context->part1 != NULL) {
            fclose(context->part1);
        }
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

static img_status segmented_read_at(img_io* io, uint64_t offset, void* data, size_t length)
{
    segmented_context* context = (segmented_context*)io->context;
    unsigned char* output = (unsigned char*)data;
    uint64_t remaining = (uint64_t)length;
    uint64_t current = offset;

    while (remaining > 0U) {
        FILE* stream;
        uint64_t local;
        uint64_t available;
        size_t chunk;

        if (current < context->half_bytes) {
            stream = context->part0;
            local = current;
            available = context->half_bytes - current;
        } else {
            stream = context->part1;
            local = current - context->half_bytes;
            available = context->size_bytes - current;
        }
        chunk = (remaining > available) ? (size_t)available : (size_t)remaining;
        if (fseek(stream, (long)local, SEEK_SET) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
        if (fread(output, 1U, chunk, stream) != chunk) {
            return IMG_STATUS_IO_ERROR;
        }
        output += chunk;
        current += (uint64_t)chunk;
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

static img_status segmented_write_at(img_io* io, uint64_t offset, const void* data, size_t length)
{
    segmented_context* context = (segmented_context*)io->context;
    const unsigned char* input = (const unsigned char*)data;
    uint64_t remaining = (uint64_t)length;
    uint64_t current = offset;

    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    while (remaining > 0U) {
        FILE* stream;
        uint64_t local;
        uint64_t available;
        size_t chunk;

        if (current < context->half_bytes) {
            stream = context->part0;
            local = current;
            available = context->half_bytes - current;
        } else {
            stream = context->part1;
            local = current - context->half_bytes;
            available = context->size_bytes - current;
        }
        chunk = (remaining > available) ? (size_t)available : (size_t)remaining;
        if (fseek(stream, (long)local, SEEK_SET) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
        if (fwrite(input, 1U, chunk, stream) != chunk) {
            return IMG_STATUS_IO_ERROR;
        }
        input += chunk;
        current += (uint64_t)chunk;
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

static img_status segmented_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value)
{
    unsigned char buffer[4096];
    uint64_t remaining = length;
    uint64_t current = offset;

    memset(buffer, (int)value, sizeof(buffer));
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(buffer)) ? sizeof(buffer) : (size_t)remaining;
        img_status status = segmented_write_at(io, current, buffer, chunk);

        if (status != IMG_STATUS_OK) {
            return status;
        }
        current += (uint64_t)chunk;
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

static img_status segmented_resize(img_io* io, uint64_t size_bytes)
{
    (void)io;
    (void)size_bytes;
    return IMG_STATUS_UNSUPPORTED;
}

static img_status segmented_flush(img_io* io)
{
    segmented_context* context = (segmented_context*)io->context;

    if ((fflush(context->part0) != 0) || (fflush(context->part1) != 0)) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status segmented_open(
    const img_open_request* request,
    img_io* out_io,
    img_open_result* out_result)
{
    segmented_context* context;
    char* parent_path = NULL;
    char* part0_path = NULL;
    char* part1_path = NULL;
    FILE* main_file = NULL;
    uint64_t size_bytes = 0U;
    uint64_t part0_size = 0U;
    uint64_t part1_size = 0U;
    int read_only;
    img_status status = IMG_STATUS_OK;

    if ((out_result == NULL) || (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if ((request == NULL) || (out_io == NULL) ||
        (request->path == NULL) || (request->path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((request->open_flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((request->open_flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((request->open_flags & (IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_ALLOW_CREATE)) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));
    read_only = (request->open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;

    main_file = fopen(request->path, "rb");
    if (main_file == NULL) {
        return IMG_STATUS_NOT_FOUND;
    }
    fclose(main_file);

    context = (segmented_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    context->read_only = read_only;

    parent_path = append_suffix(request->path, ".parent");
    part0_path = append_suffix(request->path, ".part0");
    part1_path = append_suffix(request->path, ".part1");
    if ((parent_path == NULL) || (part0_path == NULL) || (part1_path == NULL)) {
        status = IMG_STATUS_NO_MEMORY;
        goto fail;
    }

    context->parent = fopen(parent_path, "rb");
    if (context->parent == NULL) {
        status = IMG_STATUS_NOT_FOUND;
        goto fail;
    }
    if (query_size(context->parent, &size_bytes) != 0) {
        status = IMG_STATUS_IO_ERROR;
        goto fail;
    }
    if ((size_bytes == 0U) || ((size_bytes % 2U) != 0U)) {
        status = IMG_STATUS_LAYOUT_ERROR;
        goto fail;
    }

    context->part0 = fopen(part0_path, read_only ? "rb" : "r+b");
    if (context->part0 == NULL) {
        status = IMG_STATUS_NOT_FOUND;
        goto fail;
    }
    context->part1 = fopen(part1_path, read_only ? "rb" : "r+b");
    if (context->part1 == NULL) {
        status = IMG_STATUS_NOT_FOUND;
        goto fail;
    }
    if ((query_size(context->part0, &part0_size) != 0) ||
        (query_size(context->part1, &part1_size) != 0)) {
        status = IMG_STATUS_IO_ERROR;
        goto fail;
    }
    if ((part0_size != (size_bytes / 2U)) || (part1_size != (size_bytes / 2U))) {
        status = IMG_STATUS_LAYOUT_ERROR;
        goto fail;
    }

    context->size_bytes = size_bytes;
    context->half_bytes = size_bytes / 2U;
    out_io->context = context;
    out_io->size_bytes = size_bytes;
    out_io->read_at = segmented_read_at;
    out_io->write_at = segmented_write_at;
    out_io->fill_range = segmented_fill_range;
    out_io->resize = segmented_resize;
    out_io->flush = segmented_flush;
    out_io->close = segmented_close;
    free(parent_path);
    free(part0_path);
    free(part1_path);
    out_result->image_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;

fail:
    free(parent_path);
    free(part0_path);
    free(part1_path);
    {
        img_io temp_io;
        memset(&temp_io, 0, sizeof(temp_io));
        temp_io.context = context;
        segmented_close(&temp_io);
    }
    return status;
}

static const char* const SEGMENTED_EXTENSIONS[] = { ".seg" };

static const img_plugin_desc SEGMENTED_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    SEGMENTED_EXTENSIONS,
    1U,
    0U,
    segmented_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &SEGMENTED_DESC;
}
