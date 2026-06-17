#include "imgfmt/img_file.h"

#include <string.h>

static img_status validate_access_range(uint64_t size_bytes, uint64_t offset, uint64_t length)
{
    if (size_bytes == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (offset > size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (length > (size_bytes - offset)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status img_file_read_at(img_file* file, uint64_t offset, void* data, size_t length)
{
    img_status status;

    if ((file == NULL) || (file->read_at == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(file->size_bytes, offset, (uint64_t)length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return file->read_at(file, offset, data, length);
}

img_status img_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length)
{
    img_status status;

    if ((file == NULL) || (file->write_at == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(file->size_bytes, offset, (uint64_t)length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return file->write_at(file, offset, data, length);
}

img_status img_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value)
{
    img_status status;

    if ((file == NULL) || (file->fill_range == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(file->size_bytes, offset, length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return file->fill_range(file, offset, length, value);
}

img_status img_file_flush(img_file* file)
{
    if ((file == NULL) || (file->flush == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return file->flush(file);
}

void img_file_close(img_file* file)
{
    if (file == NULL) {
        return;
    }
    if (file->close != NULL) {
        file->close(file);
        return;
    }
    memset(file, 0, sizeof(*file));
}
