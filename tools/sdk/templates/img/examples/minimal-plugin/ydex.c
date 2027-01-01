#include "ydex.h"
#include "file.h"

#define YDEX_HEADER_SIZE 512u
#define YDEX_DATA_OFFSET YDEX_HEADER_SIZE
#define YDEX_VERSION 1u
#define YDEX_MAX_CAPACITY (UINT64_C(1) << 40)

static const uint8_t YDEX_MAGIC[8] = {'Y', 'U', 'M', 'E', 'D', 'E', 'X', '\0'};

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
        status = ferror(stream) ? IMG_STATUS_IO_ERROR : IMG_STATUS_LAYOUT_ERROR;
        (void)fclose(stream);
        return status;
    }
    if (memcmp(header, YDEX_MAGIC, sizeof(YDEX_MAGIC)) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (ydex_load_u32(header + 8) != YDEX_VERSION) {
        (void)fclose(stream);
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((ydex_load_u32(header + 12) != YDEX_HEADER_SIZE) ||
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

img_status ydex_open(const img_open_request* request, FILE** file, uint64_t* capacity)
{
    uint32_t flags = request->open_flags;
    int read_only = (flags & IMG_OPEN_FLAG_READ_ONLY) != 0;
    img_status status;
    if (!(flags & IMG_OPEN_FLAG_MUST_CREATE)) {
        status = ydex_open_existing(request->path, read_only, file, capacity);
        if (status != IMG_STATUS_NOT_FOUND || !(flags & IMG_OPEN_FLAG_ALLOW_CREATE)) return status;
        if (read_only) return IMG_STATUS_UNSUPPORTED;
    }
    status = ydex_create_new(request->path, request->create_size_bytes, file);
    if (status == IMG_STATUS_ALREADY_EXISTS && (flags & IMG_OPEN_FLAG_ALLOW_CREATE)) {
        return ydex_open_existing(request->path, 0, file, capacity);
    }
    if (status == IMG_STATUS_OK) *capacity = request->create_size_bytes;
    return status;
}

int ydex_position(FILE* stream, uint64_t offset)
{
    return ydex_seek(stream, YDEX_DATA_OFFSET + offset) == IMG_STATUS_OK;
}

int ydex_flush(FILE* stream)
{
    return fflush(stream) == 0 && ydex_sync(stream) == IMG_STATUS_OK;
}
