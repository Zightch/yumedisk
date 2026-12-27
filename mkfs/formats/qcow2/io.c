#include "io.h"

#include "file_ops.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <windows.h>
#else
    #include <stdio.h>
#endif

img_status io_read(FILE* stream, uint64_t offset, void* buffer, size_t length)
{
    if (stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (buffer == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (offset > (uint64_t)INT64_MAX) {
        return IMG_STATUS_IO_ERROR;
    }
    if (mkfs_file_seek(stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fread(buffer, 1U, length, stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status io_write(FILE* stream, uint64_t offset, const void* buffer, size_t length)
{
    if (stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (buffer == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (offset > (uint64_t)INT64_MAX) {
        return IMG_STATUS_IO_ERROR;
    }
    if (mkfs_file_seek(stream, offset, SEEK_SET) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (fwrite(buffer, 1U, length, stream) != length) {
        return IMG_STATUS_IO_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status io_sync(FILE* stream)
{
    if (stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return (mkfs_file_sync(stream) == 0) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
}

img_status io_size(FILE* stream, uint64_t* size_bytes)
{
    if ((stream == NULL) || (size_bytes == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return (mkfs_file_size(stream, size_bytes) == 0) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
}

int io_remove(const char* path)
{
    if (path == NULL) {
        return 0;
    }
#if defined(_WIN32)
    {
        int length;
        wchar_t* wide;

        length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
        if (length <= 0) {
            return 0;
        }
        wide = (wchar_t*)malloc((size_t)length * sizeof(wchar_t));
        if (wide == NULL) {
            return 0;
        }
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, length) != length) {
            free(wide);
            return 0;
        }
        {
            int result = (DeleteFileW(wide) != 0) ? 1 : 0;

            free(wide);
            return result;
        }
    }
#else
    return (remove(path) == 0) ? 1 : 0;
#endif
}
