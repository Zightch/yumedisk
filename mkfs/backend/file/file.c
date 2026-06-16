#include "file.h"

#include <string.h>

static mkfs_status validate_access_range(uint64_t size_bytes, uint64_t offset, uint64_t length) {
    if (offset > size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (length > (size_bytes - offset)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_file_read_at(mkfs_file* file, uint64_t offset, void* data, size_t length) {
    mkfs_status status;

    if ((file == NULL) || (file->read_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(file->size_bytes, offset, (uint64_t)length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return file->read_at(file, offset, data, length);
}

mkfs_status mkfs_file_write_at(mkfs_file* file, uint64_t offset, const void* data, size_t length) {
    mkfs_status status;

    if ((file == NULL) || (file->write_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(file->size_bytes, offset, (uint64_t)length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return file->write_at(file, offset, data, length);
}

mkfs_status mkfs_file_fill_range(mkfs_file* file, uint64_t offset, uint64_t length, uint8_t value) {
    mkfs_status status;

    if ((file == NULL) || (file->fill_range == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    status = validate_access_range(file->size_bytes, offset, length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return file->fill_range(file, offset, length, value);
}

mkfs_status mkfs_file_flush(mkfs_file* file) {
    if ((file == NULL) || (file->flush == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return file->flush(file);
}

void mkfs_file_close(mkfs_file* file) {
    if (file == NULL) {
        return;
    }
    if (file->close != NULL) {
        file->close(file);
        return;
    }
    memset(file, 0, sizeof(*file));
}
