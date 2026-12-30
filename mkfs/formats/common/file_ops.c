#include "file_ops.h"

#include <stdlib.h>
#include <errno.h>
#include <string.h>

#if defined(_WIN32)
    #include <fcntl.h>
    #include <io.h>
    #include <share.h>
    #include <sys/stat.h>
    #include <windows.h>
    #include <wchar.h>
#else
    #include <dirent.h>
    #include <sys/stat.h>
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

        if (strchr(mode, 'x') != NULL) {
            int fd = -1;
            errno_t open_error = _wsopen_s(
                &fd,
                wide_path,
                _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY,
                _SH_DENYNO,
                _S_IREAD | _S_IWRITE);
            int saved = (open_error != 0) ? open_error : errno;
            free(wide_path);
            if (open_error != 0) {
                errno = saved;
                return NULL;
            }
            stream = _wfdopen(fd, L"w+b");
            if (stream == NULL) {
                saved = errno;
                (void)_close(fd);
                errno = saved;
            }
            return stream;
        }

        stream = _wfopen(wide_path, wide_mode);
        {
            int saved = errno;
            free(wide_path);
            errno = saved;
        }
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

static int mkfs_ascii_fold(int value)
{
    if ((value >= 'A') && (value <= 'Z')) {
        return value + ('a' - 'A');
    }
    return value;
}

static int mkfs_name_has_suffix(const char* name, const char* suffix)
{
    size_t name_len = strlen(name);
    size_t suffix_len = strlen(suffix);
    size_t index;

    if (suffix_len > name_len) {
        return 0;
    }
    name += name_len - suffix_len;
    for (index = 0U; index < suffix_len; ++index) {
        if (mkfs_ascii_fold((unsigned char)name[index]) !=
            mkfs_ascii_fold((unsigned char)suffix[index])) {
            return 0;
        }
    }
    return 1;
}

#if defined(_WIN32)
static wchar_t* mkfs_utf8_to_wide(const char* text)
{
    int length;
    wchar_t* wide;

    length = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        text,
        -1,
        NULL,
        0);
    if (length <= 0) {
        return NULL;
    }
    wide = (wchar_t*)malloc((size_t)length * sizeof(wchar_t));
    if (wide == NULL) {
        return NULL;
    }
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            text,
            -1,
            wide,
            length) != length) {
        free(wide);
        return NULL;
    }
    return wide;
}
#endif

int mkfs_file_list_directory(
    const char* directory,
    const char* suffix,
    mkfs_dir_entry_callback callback,
    void* user)
{
    if ((directory == NULL) || (suffix == NULL) || (callback == NULL)) {
        return -1;
    }
    if (directory[0] == '\0') {
        directory = ".";
    }

#if defined(_WIN32)
    {
        wchar_t* wide_dir;
        wchar_t* pattern;
        HANDLE handle;
        WIN32_FIND_DATAW find_data;
        size_t dir_len;
        int need_sep;
        int result = 0;
        DWORD error;

        wide_dir = mkfs_utf8_to_wide(directory);
        if (wide_dir == NULL) {
            return -1;
        }
        dir_len = wcslen(wide_dir);
        need_sep = (dir_len == 0U) ||
                   ((wide_dir[dir_len - 1U] != L'\\') &&
                    (wide_dir[dir_len - 1U] != L'/'));
        pattern = (wchar_t*)malloc(
            (dir_len + (need_sep ? 2U : 1U) + 1U) * sizeof(wchar_t));
        if (pattern == NULL) {
            free(wide_dir);
            return -1;
        }
        memcpy(pattern, wide_dir, (dir_len + 1U) * sizeof(wchar_t));
        if (need_sep) {
            pattern[dir_len] = L'\\';
            pattern[dir_len + 1U] = L'*';
            pattern[dir_len + 2U] = L'\0';
        } else {
            pattern[dir_len] = L'*';
            pattern[dir_len + 1U] = L'\0';
        }
        handle = FindFirstFileW(pattern, &find_data);
        free(pattern);
        if (handle == INVALID_HANDLE_VALUE) {
            error = GetLastError();
            free(wide_dir);
            return (error == ERROR_FILE_NOT_FOUND) ? 0 : -1;
        }

        do {
            size_t name_len;
            size_t full_len;
            wchar_t* full;
            int utf8_len;
            char* utf8;
            int stop;

            if ((find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
                continue;
            }
            name_len = wcslen(find_data.cFileName);
            full_len = dir_len + (need_sep ? 1U : 0U) + name_len;
            full = (wchar_t*)malloc((full_len + 1U) * sizeof(wchar_t));
            if (full == NULL) {
                result = -1;
                break;
            }
            memcpy(full, wide_dir, dir_len * sizeof(wchar_t));
            if (need_sep) {
                full[dir_len] = L'\\';
            }
            memcpy(
                full + dir_len + (need_sep ? 1U : 0U),
                find_data.cFileName,
                (name_len + 1U) * sizeof(wchar_t));

            utf8_len = WideCharToMultiByte(
                CP_UTF8,
                0,
                full,
                -1,
                NULL,
                0,
                NULL,
                NULL);
            if (utf8_len <= 0) {
                free(full);
                continue;
            }
            utf8 = (char*)malloc((size_t)utf8_len);
            if (utf8 == NULL) {
                free(full);
                result = -1;
                break;
            }
            if (WideCharToMultiByte(
                    CP_UTF8,
                    0,
                    full,
                    -1,
                    utf8,
                    utf8_len,
                    NULL,
                    NULL) != utf8_len) {
                free(utf8);
                free(full);
                continue;
            }
            free(full);

            stop = 0;
            if (mkfs_name_has_suffix(utf8, suffix)) {
                stop = callback(utf8, user);
            }
            free(utf8);
            if (stop != 0) {
                result = stop;
                break;
            }
        } while (FindNextFileW(handle, &find_data));

        FindClose(handle);
        free(wide_dir);
        return result;
    }
#else
    {
        DIR* dir;
        struct dirent* entry;
        size_t dir_len;
        int need_sep;
        int result = 0;

        dir = opendir(directory);
        if (dir == NULL) {
            return -1;
        }
        dir_len = strlen(directory);
        need_sep = (directory[dir_len - 1U] != '/');

        while ((entry = readdir(dir)) != NULL) {
            size_t name_len;
            size_t full_len;
            char* full;
            struct stat status;
            int stop;

            if ((strcmp(entry->d_name, ".") == 0) ||
                (strcmp(entry->d_name, "..") == 0)) {
                continue;
            }
            name_len = strlen(entry->d_name);
            full_len = dir_len + (need_sep ? 1U : 0U) + name_len;
            full = (char*)malloc(full_len + 1U);
            if (full == NULL) {
                result = -1;
                break;
            }
            memcpy(full, directory, dir_len);
            if (need_sep) {
                full[dir_len] = '/';
            }
            memcpy(
                full + dir_len + (need_sep ? 1U : 0U),
                entry->d_name,
                name_len + 1U);

            if (!mkfs_name_has_suffix(full, suffix)) {
                free(full);
                continue;
            }
            if ((stat(full, &status) != 0) || !S_ISREG(status.st_mode)) {
                free(full);
                continue;
            }
            stop = callback(full, user);
            free(full);
            if (stop != 0) {
                result = stop;
                break;
            }
        }
        closedir(dir);
        return result;
    }
#endif
}

static img_status validate_open_flags(uint32_t flags)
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
    if (((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((flags & IMG_OPEN_FLAG_READ_ONLY) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (((flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U) &&
        ((flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    return IMG_STATUS_OK;
}

img_status mkfs_open_existing(const char* path, int read_only, FILE** stream)
{
    errno = 0;
    *stream = mkfs_file_open_utf8(path, read_only ? "rb" : "r+b");
    if (*stream != NULL) {
        return IMG_STATUS_OK;
    }
    return (errno == ENOENT) ? IMG_STATUS_NOT_FOUND : IMG_STATUS_IO_ERROR;
}

static img_status open_and_measure(
    const char* path, int read_only, FILE** stream, uint64_t* size_bytes)
{
    img_status status = mkfs_open_existing(path, read_only, stream);
    if (status == IMG_STATUS_OK && mkfs_file_size(*stream, size_bytes) != 0) {
        (void)fclose(*stream);
        return IMG_STATUS_IO_ERROR;
    }
    return status;
}

img_status mkfs_open_image(
    const char* path,
    uint32_t flags,
    mkfs_prepare_image prepare,
    void* user,
    FILE** stream,
    uint64_t* size_bytes,
    int* initialize)
{
    img_status status = validate_open_flags(flags);
    int read_only = (flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;
    int must_create = (flags & IMG_OPEN_FLAG_MUST_CREATE) != 0U;
    int allow_create = (flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U;

    if (status != IMG_STATUS_OK) {
        return status;
    }
    *stream = NULL;
    *size_bytes = 0U;
    *initialize = 0;
    if (!must_create) {
        status = open_and_measure(path, read_only, stream, size_bytes);
        if (status == IMG_STATUS_OK) {
            if ((*size_bytes != 0U) || !allow_create || read_only) {
                return IMG_STATUS_OK;
            }
        } else if ((status != IMG_STATUS_NOT_FOUND) || !allow_create) {
            return status;
        } else if (read_only) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    }

    if (prepare != NULL) {
        status = prepare(user);
        if (status != IMG_STATUS_OK) {
            /* MUST_CREATE 已有目标优先报告冲突。检查结果不用于决定是否写入。 */
            if (must_create && (mkfs_open_existing(path, 1, stream) == IMG_STATUS_OK)) {
                status = IMG_STATUS_ALREADY_EXISTS;
            }
            if (*stream != NULL) {
                (void)fclose(*stream);
            }
            return status;
        }
    }

    if (*stream == NULL) {
        errno = 0;
        *stream = mkfs_file_open_utf8(path, "w+bx");
        if (*stream == NULL) {
            if (errno != EEXIST) {
                return IMG_STATUS_IO_ERROR;
            }
            if (must_create) {
                return IMG_STATUS_ALREADY_EXISTS;
            }
            /* ALLOW_CREATE 竞争失败时只打开胜者的文件，不再次初始化。 */
            return open_and_measure(path, 0, stream, size_bytes);
        }
    }
    *initialize = 1;
    return IMG_STATUS_OK;
}
