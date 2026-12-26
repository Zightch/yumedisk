#include "host.h"

#include "../common/file_ops.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <windows.h>
    #include <wchar.h>
#endif

static img_status vmdk_host_check_range(
    const vmdk_host* host,
    uint64_t offset,
    uint64_t length)
{
    if (host == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > host->size_bytes) || (length > (host->size_bytes - offset))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_host_read_at(
    const vmdk_host* host,
    uint64_t offset,
    void* data,
    size_t length)
{
    img_status status;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vmdk_host_check_range(host, offset, (uint64_t)length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (mkfs_file_seek(host->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, host->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_host_write_at(
    const vmdk_host* host,
    uint64_t offset,
    const void* data,
    size_t length)
{
    img_status status;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vmdk_host_check_range(host, offset, (uint64_t)length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (mkfs_file_seek(host->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, host->stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_host_fill_range(
    const vmdk_host* host,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    img_status status;
    uint8_t buffer[65536];
    uint64_t remaining;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vmdk_host_check_range(host, offset, length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (mkfs_file_seek(host->stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    memset(buffer, (int)value, sizeof(buffer));
    remaining = length;
    while (remaining > 0U) {
        size_t chunk = (remaining > (uint64_t)sizeof(buffer))
            ? sizeof(buffer)
            : (size_t)remaining;

        if (fwrite(buffer, 1U, chunk, host->stream) != chunk) {
            return IMG_STATUS_IO_ERROR;
        }
        remaining -= (uint64_t)chunk;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_host_resize(vmdk_host* host, uint64_t size_bytes)
{
    uint8_t zero = 0U;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (size_bytes == host->size_bytes) {
        return IMG_STATUS_OK;
    }
    if (size_bytes < host->size_bytes) {
        if (mkfs_file_truncate(host->stream, size_bytes) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
        host->size_bytes = size_bytes;
        return IMG_STATUS_OK;
    }
    if (size_bytes == 0U) {
        if (mkfs_file_truncate(host->stream, 0U) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
        host->size_bytes = 0U;
        return IMG_STATUS_OK;
    }
    if (mkfs_file_seek(host->stream, size_bytes - 1U, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fwrite(&zero, 1U, 1U, host->stream) != 1U) {
        return IMG_STATUS_IO_ERROR;
    }
    host->size_bytes = size_bytes;
    return IMG_STATUS_OK;
}

img_status vmdk_host_flush(const vmdk_host* host)
{
    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return (fflush(host->stream) == 0) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
    }
    if (mkfs_file_sync(host->stream) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

void vmdk_host_close(vmdk_host* host)
{
    if (host == NULL) {
        return;
    }
    if (host->stream != NULL) {
        (void)fclose(host->stream);
        host->stream = NULL;
    }
    host->size_bytes = 0U;
    host->read_only = 0;
}

int vmdk_host_remove_file(const char* path)
{
    if ((path == NULL) || (path[0] == '\0')) {
        return -1;
    }
#if defined(_WIN32)
    {
        int length;
        wchar_t* wide_path;
        BOOL removed;

        length = MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            path,
            -1,
            NULL,
            0);
        if (length <= 0) {
            return -1;
        }
        wide_path = (wchar_t*)malloc((size_t)length * sizeof(wchar_t));
        if (wide_path == NULL) {
            return -1;
        }
        if (MultiByteToWideChar(
                CP_UTF8,
                MB_ERR_INVALID_CHARS,
                path,
                -1,
                wide_path,
                length) != length) {
            free(wide_path);
            return -1;
        }
        removed = DeleteFileW(wide_path);
        free(wide_path);
        return removed ? 0 : -1;
    }
#else
    return remove(path);
#endif
}

img_status vmdk_host_replace_file(
    const char* source_path,
    const char* target_path)
{
    if ((source_path == NULL) || (source_path[0] == '\0') ||
        (target_path == NULL) || (target_path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
#if defined(_WIN32)
    {
        int source_length;
        int target_length;
        wchar_t* wide_source;
        wchar_t* wide_target;
        BOOL replaced;

        source_length = MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            source_path,
            -1,
            NULL,
            0);
        target_length = MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            target_path,
            -1,
            NULL,
            0);
        if ((source_length <= 0) || (target_length <= 0)) {
            return IMG_STATUS_IO_ERROR;
        }
        wide_source =
            (wchar_t*)malloc((size_t)source_length * sizeof(wchar_t));
        wide_target =
            (wchar_t*)malloc((size_t)target_length * sizeof(wchar_t));
        if ((wide_source == NULL) || (wide_target == NULL)) {
            free(wide_source);
            free(wide_target);
            return IMG_STATUS_NO_MEMORY;
        }
        if ((MultiByteToWideChar(
                 CP_UTF8,
                 MB_ERR_INVALID_CHARS,
                 source_path,
                 -1,
                 wide_source,
                 source_length) != source_length) ||
            (MultiByteToWideChar(
                 CP_UTF8,
                 MB_ERR_INVALID_CHARS,
                 target_path,
                 -1,
                 wide_target,
                 target_length) != target_length)) {
            free(wide_source);
            free(wide_target);
            return IMG_STATUS_IO_ERROR;
        }
        replaced = MoveFileExW(
            wide_source,
            wide_target,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        free(wide_source);
        free(wide_target);
        return replaced ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
    }
#else
    return (rename(source_path, target_path) == 0)
        ? IMG_STATUS_OK
        : IMG_STATUS_IO_ERROR;
#endif
}
