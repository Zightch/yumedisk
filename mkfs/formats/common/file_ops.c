#include "file_ops.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <io.h>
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
