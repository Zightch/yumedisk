/* File operations for Windows UTF-8 paths and POSIX. Included only by ydex.c. */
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
