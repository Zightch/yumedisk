#include "file_ops.h"

#include <stdlib.h>

#if defined(_WIN32)
    #include <io.h>
    #include <windows.h>
    #include <wchar.h>
#else
    #include <sys/types.h>
    #include <unistd.h>
#endif

FILE* mkfs_file_open_utf8(const char* path, const char* mode)
{
    if ((path == NULL) || (mode == NULL)) {
        return NULL;
    }

#if defined(_WIN32)
    {
        int path_length;
        int mode_length;
        wchar_t* wide_path;
        wchar_t wide_mode[16];
        FILE* stream;

        mode_length = 0;
        while (mode[mode_length] != '\0') {
            if ((size_t)mode_length >= (sizeof(wide_mode) / sizeof(wide_mode[0])) - 1U) {
                return NULL;
            }
            wide_mode[mode_length] = (wchar_t)(unsigned char)mode[mode_length];
            mode_length += 1;
        }
        wide_mode[mode_length] = L'\0';

        path_length = MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            path,
            -1,
            NULL,
            0);
        if (path_length <= 0) {
            return NULL;
        }
        wide_path = (wchar_t*)malloc((size_t)path_length * sizeof(wchar_t));
        if (wide_path == NULL) {
            return NULL;
        }
        if (MultiByteToWideChar(
                CP_UTF8,
                MB_ERR_INVALID_CHARS,
                path,
                -1,
                wide_path,
                path_length) != path_length) {
            free(wide_path);
            return NULL;
        }

        stream = _wfopen(wide_path, wide_mode);
        free(wide_path);
        return stream;
    }
#else
    return fopen(path, mode);
#endif
}

int mkfs_file_seek(FILE* stream, uint64_t offset, int whence)
{
    if (stream == NULL) {
        return -1;
    }
#if defined(_WIN32)
    if (offset > (uint64_t)INT64_MAX) {
        return -1;
    }
    return _fseeki64(stream, (__int64)offset, whence);
#else
    if (offset > (uint64_t)INT64_MAX) {
        return -1;
    }
    return fseeko(stream, (off_t)offset, whence);
#endif
}

int mkfs_file_tell(FILE* stream, uint64_t* offset)
{
    if ((stream == NULL) || (offset == NULL)) {
        return -1;
    }
#if defined(_WIN32)
    {
        __int64 position = _ftelli64(stream);

        if (position < 0) {
            return -1;
        }
        *offset = (uint64_t)position;
        return 0;
    }
#else
    {
        off_t position = ftello(stream);

        if (position < 0) {
            return -1;
        }
        *offset = (uint64_t)position;
        return 0;
    }
#endif
}

int mkfs_file_size(FILE* stream, uint64_t* size_bytes)
{
    uint64_t current;
    uint64_t end;

    if ((stream == NULL) || (size_bytes == NULL)) {
        return -1;
    }
    if (mkfs_file_tell(stream, &current) != 0) {
        return -1;
    }
    if (mkfs_file_seek(stream, 0U, SEEK_END) != 0) {
        return -1;
    }
    if (mkfs_file_tell(stream, &end) != 0) {
        return -1;
    }
    if (mkfs_file_seek(stream, current, SEEK_SET) != 0) {
        return -1;
    }
    *size_bytes = end;
    return 0;
}

int mkfs_file_truncate(FILE* stream, uint64_t size_bytes)
{
    if (stream == NULL) {
        return -1;
    }
    if (fflush(stream) != 0) {
        return -1;
    }
#if defined(_WIN32)
    {
        intptr_t handle_value;
        HANDLE handle;
        LARGE_INTEGER position;

        if (size_bytes > (uint64_t)INT64_MAX) {
            return -1;
        }
        handle_value = _get_osfhandle(_fileno(stream));
        if (handle_value == -1) {
            return -1;
        }
        handle = (HANDLE)handle_value;
        position.QuadPart = (LONGLONG)size_bytes;
        if (!SetFilePointerEx(handle, position, NULL, FILE_BEGIN)) {
            return -1;
        }
        if (!SetEndOfFile(handle)) {
            return -1;
        }
        if (_fseeki64(stream, (__int64)size_bytes, SEEK_SET) != 0) {
            return -1;
        }
        return 0;
    }
#else
    if (size_bytes > (uint64_t)INT64_MAX) {
        return -1;
    }
    return ftruncate(fileno(stream), (off_t)size_bytes);
#endif
}

int mkfs_file_sync(FILE* stream)
{
    if (stream == NULL) {
        return -1;
    }
    if (fflush(stream) != 0) {
        return -1;
    }
#if defined(_WIN32)
    {
        intptr_t handle_value = _get_osfhandle(_fileno(stream));

        if (handle_value == -1) {
            return -1;
        }
        if (!FlushFileBuffers((HANDLE)handle_value)) {
            return -1;
        }
        return 0;
    }
#else
    return fsync(fileno(stream));
#endif
}
