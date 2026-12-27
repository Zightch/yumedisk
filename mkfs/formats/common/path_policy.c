#include "path_policy.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <wchar.h>
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

static unsigned char ascii_lower(unsigned char value)
{
    if ((value >= 'A') && (value <= 'Z')) {
        return (unsigned char)(value + ('a' - 'A'));
    }
    return value;
}

static int ascii_ci_equal(const char* text, size_t length, const char* expected)
{
    size_t expected_length = strlen(expected);
    size_t index;

    if (length != expected_length) {
        return 0;
    }
    for (index = 0U; index < length; ++index) {
        if (ascii_lower((unsigned char)text[index]) !=
            (unsigned char)expected[index]) {
            return 0;
        }
    }
    return 1;
}

static int component_is_reserved_device(const char* component, size_t length)
{
    size_t base_length = 0U;

    while ((base_length < length) && (component[base_length] != '.')) {
        base_length += 1U;
    }
    if (ascii_ci_equal(component, base_length, "con") ||
        ascii_ci_equal(component, base_length, "prn") ||
        ascii_ci_equal(component, base_length, "aux") ||
        ascii_ci_equal(component, base_length, "nul")) {
        return 1;
    }
    if ((base_length == 4U) &&
        (ascii_ci_equal(component, 3U, "com") ||
         ascii_ci_equal(component, 3U, "lpt")) &&
        (component[3] >= '1') && (component[3] <= '9')) {
        return 1;
    }
    return 0;
}

/* Strict UTF-8 decoder with rejection of overlong forms, surrogates and
 * values above U+10FFFF.  Printable check treats C0, DEL and C1 as control. */
static int decode_utf8(
    const uint8_t* data,
    size_t length,
    size_t* consumed,
    uint32_t* out_codepoint)
{
    uint8_t first;

    if ((data == NULL) || (length == 0U)) {
        return 0;
    }
    first = data[0];
    if (first < 0x80U) {
        *consumed = 1U;
        *out_codepoint = (uint32_t)first;
        return 1;
    }
    if ((first >= 0xc2U) && (first <= 0xdfU)) {
        if ((length < 2U) || ((data[1] & 0xc0U) != 0x80U)) {
            return 0;
        }
        *consumed = 2U;
        *out_codepoint = ((uint32_t)(first & 0x1fU) << 6) |
            (uint32_t)(data[1] & 0x3fU);
        return 1;
    }
    if ((first >= 0xe0U) && (first <= 0xefU)) {
        uint8_t second;
        uint8_t low = 0x80U;
        uint8_t high = 0xbfU;

        if (length < 3U) {
            return 0;
        }
        second = data[1];
        if (first == 0xe0U) {
            low = 0xa0U;
        } else if (first == 0xedU) {
            high = 0x9fU;
        }
        if ((second < low) || (second > high) ||
            ((data[2] & 0xc0U) != 0x80U)) {
            return 0;
        }
        *consumed = 3U;
        *out_codepoint = ((uint32_t)(first & 0x0fU) << 12) |
            ((uint32_t)(second & 0x3fU) << 6) |
            (uint32_t)(data[2] & 0x3fU);
        return 1;
    }
    if ((first >= 0xf0U) && (first <= 0xf4U)) {
        uint8_t second;
        uint8_t low = 0x80U;
        uint8_t high = 0xbfU;

        if (length < 4U) {
            return 0;
        }
        second = data[1];
        if (first == 0xf0U) {
            low = 0x90U;
        } else if (first == 0xf4U) {
            high = 0x8fU;
        }
        if ((second < low) || (second > high) ||
            ((data[2] & 0xc0U) != 0x80U) ||
            ((data[3] & 0xc0U) != 0x80U)) {
            return 0;
        }
        *consumed = 4U;
        *out_codepoint = ((uint32_t)(first & 0x07U) << 18) |
            ((uint32_t)(second & 0x3fU) << 12) |
            ((uint32_t)(data[2] & 0x3fU) << 6) |
            (uint32_t)(data[3] & 0x3fU);
        return 1;
    }
    return 0;
}

static int name_bytes_valid(const uint8_t* name, size_t length)
{
    size_t position = 0U;

    while (position < length) {
        size_t consumed = 0U;
        uint32_t codepoint = 0U;
        uint8_t first = name[position];

        if (decode_utf8(name + position, length - position, &consumed, &codepoint) == 0) {
            return 0;
        }
        if ((codepoint < 0x20U) || (codepoint == 0x7fU) ||
            ((codepoint >= 0x80U) && (codepoint <= 0x9fU))) {
            return 0;
        }
        if (consumed == 1U) {
            switch (first) {
            case '<':
            case '>':
            case ':':
            case '"':
            case '|':
            case '?':
            case '*':
                return 0;
            default:
                break;
            }
        }
        position += consumed;
    }
    return 1;
}

static int is_separator(uint8_t value)
{
    return (value == '/') || (value == '\\');
}

img_status path_policy_normalize_relative(
    const uint8_t* name,
    size_t name_length,
    char* out,
    size_t out_capacity)
{
    size_t position = 0U;
    size_t out_length = 0U;

    if ((name == NULL) || (out == NULL) || (out_capacity == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((name_length == 0U) ||
        (name_length > PATH_POLICY_NAME_MAX) ||
        (name_length >= out_capacity)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (name_bytes_valid(name, name_length) == 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (is_separator(name[0]) != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    while (position < name_length) {
        size_t start;
        size_t component_length;
        size_t index;

        if (is_separator(name[position]) != 0) {
            return IMG_STATUS_UNSUPPORTED;
        }
        start = position;
        while ((position < name_length) && (is_separator(name[position]) == 0)) {
            position += 1U;
        }
        component_length = position - start;
        if ((component_length == 0U) || (component_length > 255U)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        if ((component_length == 1U) && (name[start] == '.')) {
            /* Current-directory component: normalized away. */
        } else if ((component_length == 2U) && (name[start] == '.') &&
                   (name[start + 1U] == '.')) {
            return IMG_STATUS_UNSUPPORTED;
        } else {
            const char* component = (const char*)(name + start);

            if ((component[component_length - 1U] == '.') ||
                (component[component_length - 1U] == ' ')) {
                return IMG_STATUS_UNSUPPORTED;
            }
            if (component_is_reserved_device(component, component_length) != 0) {
                return IMG_STATUS_UNSUPPORTED;
            }
            if (out_length > 0U) {
                if ((out_length + 1U) >= out_capacity) {
                    return IMG_STATUS_UNSUPPORTED;
                }
                out[out_length] = '/';
                out_length += 1U;
            }
            if ((out_length + component_length) >= out_capacity) {
                return IMG_STATUS_UNSUPPORTED;
            }
            for (index = 0U; index < component_length; ++index) {
                out[out_length + index] = component[index];
            }
            out_length += component_length;
        }
        if (position < name_length) {
            position += 1U;
            if (position == name_length) {
                return IMG_STATUS_UNSUPPORTED;
            }
        }
    }
    if (out_length == 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    out[out_length] = '\0';
    return IMG_STATUS_OK;
}

#if !defined(_WIN32)

static char* posix_directory_of(const char* path)
{
    const char* last_separator = strrchr(path, '/');
    size_t length;
    char* directory;

    if (last_separator == NULL) {
        directory = (char*)malloc(2U);
        if (directory != NULL) {
            directory[0] = '.';
            directory[1] = '\0';
        }
        return directory;
    }
    if (last_separator == path) {
        directory = (char*)malloc(2U);
        if (directory != NULL) {
            directory[0] = '/';
            directory[1] = '\0';
        }
        return directory;
    }
    length = (size_t)(last_separator - path);
    directory = (char*)malloc(length + 1U);
    if (directory == NULL) {
        return NULL;
    }
    memcpy(directory, path, length);
    directory[length] = '\0';
    return directory;
}

static img_status posix_status_from_errno(int value)
{
    if ((value == ENOENT) || (value == ENOTDIR)) {
        return IMG_STATUS_NOT_FOUND;
    }
    if ((value == ELOOP) || (value == ENAMETOOLONG)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    return IMG_STATUS_IO_ERROR;
}

static img_status posix_open_regular_fd(int fd, FILE** out_stream)
{
    struct stat status;
    FILE* stream;

    if (fstat(fd, &status) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (!S_ISREG(status.st_mode)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    stream = fdopen(fd, "rb");
    if (stream == NULL) {
        return IMG_STATUS_IO_ERROR;
    }
    *out_stream = stream;
    return IMG_STATUS_OK;
}

img_status path_policy_open_relative_readonly(
    const char* base_image_path,
    const uint8_t* name,
    size_t name_length,
    FILE** out_stream,
    path_identity* out_identity,
    char** out_resolved_path)
{
    char normalized[PATH_POLICY_NAME_MAX + 1U];
    char* directory = NULL;
    char* resolved = NULL;
    int root_fd = -1;
    int current_fd = -1;
    int final_fd = -1;
    size_t directory_length;
    size_t normalized_length;
    size_t position = 0U;
    img_status status;

    if ((base_image_path == NULL) || (name == NULL) || (out_stream == NULL) ||
        (out_identity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    if (out_resolved_path != NULL) {
        *out_resolved_path = NULL;
    }
    status = path_policy_normalize_relative(
        name,
        name_length,
        normalized,
        sizeof(normalized));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    directory = posix_directory_of(base_image_path);
    if (directory == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    root_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) {
        status = posix_status_from_errno(errno);
        goto cleanup;
    }
    current_fd = root_fd;
    root_fd = -1;
    normalized_length = strlen(normalized);
    while (position < normalized_length) {
        size_t component_end = position;
        size_t component_length;
        char component[256];
        int last;
        struct stat entry_status;
        int flags;

        while ((component_end < normalized_length) &&
               (normalized[component_end] != '/')) {
            component_end += 1U;
        }
        component_length = component_end - position;
        if ((component_length == 0U) || (component_length >= sizeof(component))) {
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        }
        memcpy(component, normalized + position, component_length);
        component[component_length] = '\0';
        last = (component_end >= normalized_length) ? 1 : 0;

        if (fstatat(current_fd, component, &entry_status, AT_SYMLINK_NOFOLLOW) != 0) {
            status = posix_status_from_errno(errno);
            goto cleanup;
        }
        if (S_ISLNK(entry_status.st_mode)) {
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        }
        if (last != 0) {
            if (!S_ISREG(entry_status.st_mode)) {
                status = IMG_STATUS_UNSUPPORTED;
                goto cleanup;
            }
            flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW;
            final_fd = openat(current_fd, component, flags);
            if (final_fd < 0) {
                status = posix_status_from_errno(errno);
                goto cleanup;
            }
            {
                struct stat final_status;
                int result = posix_open_regular_fd(final_fd, out_stream);

                if (result != IMG_STATUS_OK) {
                    status = result;
                    goto cleanup;
                }
                final_fd = -1;
                if (fstat(fileno(*out_stream), &final_status) != 0) {
                    status = IMG_STATUS_IO_ERROR;
                    goto cleanup;
                }
                out_identity->volume = (uint64_t)final_status.st_dev;
                out_identity->file_high = 0U;
                out_identity->file_low = (uint64_t)final_status.st_ino;
            }
        } else {
            int next_fd;

            if (!S_ISDIR(entry_status.st_mode)) {
                status = IMG_STATUS_NOT_FOUND;
                goto cleanup;
            }
            flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
            next_fd = openat(current_fd, component, flags);
            if (next_fd < 0) {
                status = posix_status_from_errno(errno);
                goto cleanup;
            }
            close(current_fd);
            current_fd = next_fd;
        }
        position = component_end;
        if (position < normalized_length) {
            position += 1U;
        }
    }
    if (out_resolved_path != NULL) {
        directory_length = strlen(directory);
        resolved = (char*)malloc(
            directory_length + normalized_length + 2U);
        if (resolved == NULL) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
        memcpy(resolved, directory, directory_length);
        if ((directory_length > 0U) &&
            (resolved[directory_length - 1U] != '/')) {
            resolved[directory_length] = '/';
            directory_length += 1U;
        }
        memcpy(resolved + directory_length, normalized, normalized_length + 1U);
        *out_resolved_path = resolved;
        resolved = NULL;
    }
    status = IMG_STATUS_OK;

cleanup:
    if (final_fd >= 0) {
        close(final_fd);
    }
    if (current_fd >= 0) {
        close(current_fd);
    }
    if (root_fd >= 0) {
        close(root_fd);
    }
    free(resolved);
    free(directory);
    if (status != IMG_STATUS_OK) {
        if (out_stream != NULL) {
            if (*out_stream != NULL) {
                fclose(*out_stream);
                *out_stream = NULL;
            }
        }
        if (out_resolved_path != NULL) {
            free(*out_resolved_path);
            *out_resolved_path = NULL;
        }
    }
    return status;
}

img_status path_policy_open_readonly(
    const char* host_path,
    FILE** out_stream,
    path_identity* out_identity)
{
    int fd;
    struct stat status;
    img_status result;

    if ((host_path == NULL) || (out_stream == NULL) || (out_identity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    fd = open(host_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return posix_status_from_errno(errno);
    }
    if (fstat(fd, &status) != 0) {
        close(fd);
        return IMG_STATUS_IO_ERROR;
    }
    if (!S_ISREG(status.st_mode)) {
        close(fd);
        return IMG_STATUS_UNSUPPORTED;
    }
    result = posix_open_regular_fd(fd, out_stream);
    if (result != IMG_STATUS_OK) {
        close(fd);
        return result;
    }
    out_identity->volume = (uint64_t)status.st_dev;
    out_identity->file_high = 0U;
    out_identity->file_low = (uint64_t)status.st_ino;
    return IMG_STATUS_OK;
}

img_status path_policy_stream_identity(
    FILE* stream,
    path_identity* out_identity)
{
    int fd;
    struct stat status;

    if ((stream == NULL) || (out_identity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    fd = fileno(stream);
    if ((fd < 0) || (fstat(fd, &status) != 0)) {
        return IMG_STATUS_IO_ERROR;
    }
    if (!S_ISREG(status.st_mode)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    out_identity->volume = (uint64_t)status.st_dev;
    out_identity->file_high = 0U;
    out_identity->file_low = (uint64_t)status.st_ino;
    return IMG_STATUS_OK;
}

#else

static wchar_t* wide_from_utf8(const char* text)
{
    int length;
    wchar_t* wide;

    length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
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

static char* utf8_from_wide(const wchar_t* wide)
{
    int length;
    char* utf8;

    length = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
    if (length <= 0) {
        return NULL;
    }
    utf8 = (char*)malloc((size_t)length);
    if (utf8 == NULL) {
        return NULL;
    }
    if (WideCharToMultiByte(
            CP_UTF8,
            0,
            wide,
            -1,
            utf8,
            length,
            NULL,
            NULL) != length) {
        free(utf8);
        return NULL;
    }
    return utf8;
}

static int wide_is_separator(wchar_t value)
{
    return (value == L'/') || (value == L'\\');
}

static wchar_t* wide_directory_of(const wchar_t* path)
{
    size_t length = wcslen(path);
    size_t position = length;
    wchar_t* directory;

    while (position > 0U) {
        if (wide_is_separator(path[position - 1U])) {
            break;
        }
        position -= 1U;
    }
    if (position == 0U) {
        directory = (wchar_t*)malloc(2U * sizeof(wchar_t));
        if (directory != NULL) {
            directory[0] = L'.';
            directory[1] = L'\0';
        }
        return directory;
    }
    /* Keep the trailing separator so root forms such as "C:\" stay valid. */
    directory = (wchar_t*)malloc((position + 1U) * sizeof(wchar_t));
    if (directory == NULL) {
        return NULL;
    }
    memcpy(directory, path, position * sizeof(wchar_t));
    directory[position] = L'\0';
    return directory;
}

static img_status windows_status_from_error(DWORD error)
{
    if ((error == ERROR_FILE_NOT_FOUND) || (error == ERROR_PATH_NOT_FOUND)) {
        return IMG_STATUS_NOT_FOUND;
    }
    return IMG_STATUS_IO_ERROR;
}

static int wide_starts_with_ci(const wchar_t* path, const wchar_t* prefix)
{
    size_t index;
    size_t prefix_length = wcslen(prefix);

    for (index = 0U; index < prefix_length; ++index) {
        wchar_t left = path[index];
        wchar_t right = prefix[index];

        if (left == L'\0') {
            return 0;
        }
        if ((left >= L'A') && (left <= L'Z')) {
            left = (wchar_t)(left + (L'a' - L'A'));
        }
        if ((right >= L'A') && (right <= L'Z')) {
            right = (wchar_t)(right + (L'a' - L'A'));
        }
        if (left != right) {
            return 0;
        }
    }
    return 1;
}

static img_status windows_final_path(HANDLE handle, wchar_t** out_path)
{
    DWORD capacity = 512U;
    wchar_t* buffer = NULL;

    for (;;) {
        DWORD length;
        wchar_t* next;

        next = (wchar_t*)malloc((size_t)capacity * sizeof(wchar_t));
        if (next == NULL) {
            free(buffer);
            return IMG_STATUS_NO_MEMORY;
        }
        buffer = next;
        length = GetFinalPathNameByHandleW(
            handle,
            buffer,
            capacity,
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (length == 0U) {
            free(buffer);
            return IMG_STATUS_IO_ERROR;
        }
        if (length < capacity) {
            *out_path = buffer;
            return IMG_STATUS_OK;
        }
        capacity = length + 1U;
        if (capacity > 32768U) {
            free(buffer);
            return IMG_STATUS_UNSUPPORTED;
        }
    }
}

static void trim_trailing_separators(wchar_t* path)
{
    size_t length = wcslen(path);

    while (length > 1U) {
        wchar_t* tail = path + length - 1U;

        if (wide_is_separator(*tail) == 0) {
            break;
        }
        if ((length >= 3U) && (path[length - 2U] == L':')) {
            break;
        }
        *tail = L'\0';
        length -= 1U;
    }
}

img_status path_policy_open_relative_readonly(
    const char* base_image_path,
    const uint8_t* name,
    size_t name_length,
    FILE** out_stream,
    path_identity* out_identity,
    char** out_resolved_path)
{
    char normalized[PATH_POLICY_NAME_MAX + 1U];
    wchar_t* wide_base = NULL;
    wchar_t* directory = NULL;
    wchar_t* canonical_root = NULL;
    wchar_t* canonical_file = NULL;
    wchar_t* accumulated = NULL;
    wchar_t* wide_name = NULL;
    HANDLE root_handle = INVALID_HANDLE_VALUE;
    HANDLE file_handle = INVALID_HANDLE_VALUE;
    size_t accumulated_capacity;
    size_t directory_length;
    size_t normalized_length;
    size_t position = 0U;
    img_status status;

    if ((base_image_path == NULL) || (name == NULL) || (out_stream == NULL) ||
        (out_identity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    if (out_resolved_path != NULL) {
        *out_resolved_path = NULL;
    }
    status = path_policy_normalize_relative(
        name,
        name_length,
        normalized,
        sizeof(normalized));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    wide_name = wide_from_utf8(normalized);
    wide_base = wide_from_utf8(base_image_path);
    if ((wide_name == NULL) || (wide_base == NULL)) {
        status = IMG_STATUS_UNSUPPORTED;
        goto cleanup;
    }
    directory = wide_directory_of(wide_base);
    if (directory == NULL) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }
    root_handle = CreateFileW(
        directory,
        FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        NULL);
    if (root_handle == INVALID_HANDLE_VALUE) {
        status = windows_status_from_error(GetLastError());
        goto cleanup;
    }
    status = windows_final_path(root_handle, &canonical_root);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    trim_trailing_separators(canonical_root);

    directory_length = wcslen(directory);
    normalized_length = strlen(normalized);
    accumulated_capacity = directory_length + normalized_length + 2U;
    accumulated = (wchar_t*)malloc(accumulated_capacity * sizeof(wchar_t));
    if (accumulated == NULL) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }
    memcpy(accumulated, directory, (directory_length + 1U) * sizeof(wchar_t));

    while (position < normalized_length) {
        size_t component_end = position;
        size_t component_length;
        size_t accumulated_length;
        DWORD attributes;
        int last;

        while ((component_end < normalized_length) &&
               (normalized[component_end] != '/')) {
            component_end += 1U;
        }
        component_length = component_end - position;
        last = (component_end >= normalized_length) ? 1 : 0;
        accumulated_length = wcslen(accumulated);
        if ((accumulated_length > 0U) &&
            (wide_is_separator(accumulated[accumulated_length - 1U]) == 0)) {
            if ((accumulated_length + 1U) >= accumulated_capacity) {
                status = IMG_STATUS_UNSUPPORTED;
                goto cleanup;
            }
            accumulated[accumulated_length] = L'\\';
            accumulated[accumulated_length + 1U] = L'\0';
            accumulated_length += 1U;
        }
        if ((accumulated_length + component_length) >= accumulated_capacity) {
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        }
        {
            size_t index;

            for (index = 0U; index < component_length; ++index) {
                accumulated[accumulated_length + index] =
                    (wchar_t)(unsigned char)normalized[position + index];
            }
        }
        accumulated[accumulated_length + component_length] = L'\0';

        attributes = GetFileAttributesW(accumulated);
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            status = windows_status_from_error(GetLastError());
            goto cleanup;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        }
        if (last != 0) {
            if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
                status = IMG_STATUS_UNSUPPORTED;
                goto cleanup;
            }
        } else if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U) {
            status = IMG_STATUS_NOT_FOUND;
            goto cleanup;
        }
        position = component_end;
        if (position < normalized_length) {
            position += 1U;
        }
    }

    file_handle = CreateFileW(
        accumulated,
        GENERIC_READ | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        NULL);
    if (file_handle == INVALID_HANDLE_VALUE) {
        status = windows_status_from_error(GetLastError());
        goto cleanup;
    }
    {
        BY_HANDLE_FILE_INFORMATION info;

        if (!GetFileInformationByHandle(file_handle, &info)) {
            status = IMG_STATUS_IO_ERROR;
            goto cleanup;
        }
        if (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) ||
            ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)) {
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        }
        status = windows_final_path(file_handle, &canonical_file);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        trim_trailing_separators(canonical_file);
        {
            size_t root_length = wcslen(canonical_root);
            size_t file_length = wcslen(canonical_file);

            if ((file_length <= root_length) ||
                (wide_starts_with_ci(canonical_file, canonical_root) == 0)) {
                status = IMG_STATUS_UNSUPPORTED;
                goto cleanup;
            }
            if ((canonical_root[root_length - 1U] != L'\\') &&
                (canonical_root[root_length - 1U] != L'/') &&
                (canonical_file[root_length] != L'\\') &&
                (canonical_file[root_length] != L'/')) {
                status = IMG_STATUS_UNSUPPORTED;
                goto cleanup;
            }
        }
        out_identity->volume = (uint64_t)info.dwVolumeSerialNumber;
        out_identity->file_high = (uint64_t)info.nFileIndexHigh;
        out_identity->file_low = (uint64_t)info.nFileIndexLow;
    }
    {
        int fd;
        FILE* stream;

        SetHandleInformation(file_handle, HANDLE_FLAG_INHERIT, 0U);
        fd = _open_osfhandle((intptr_t)file_handle, _O_RDONLY | _O_BINARY);
        if (fd == -1) {
            status = IMG_STATUS_IO_ERROR;
            goto cleanup;
        }
        file_handle = INVALID_HANDLE_VALUE;
        stream = _fdopen(fd, "rb");
        if (stream == NULL) {
            _close(fd);
            status = IMG_STATUS_IO_ERROR;
            goto cleanup;
        }
        *out_stream = stream;
    }
    if (out_resolved_path != NULL) {
        char* resolved = utf8_from_wide(accumulated);

        if (resolved == NULL) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
        *out_resolved_path = resolved;
    }
    status = IMG_STATUS_OK;

cleanup:
    if (file_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(file_handle);
    }
    if (root_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(root_handle);
    }
    free(accumulated);
    free(canonical_file);
    free(canonical_root);
    free(directory);
    free(wide_base);
    free(wide_name);
    if (status != IMG_STATUS_OK) {
        if (out_stream != NULL) {
            if (*out_stream != NULL) {
                fclose(*out_stream);
                *out_stream = NULL;
            }
        }
        if (out_resolved_path != NULL) {
            free(*out_resolved_path);
            *out_resolved_path = NULL;
        }
    }
    return status;
}

img_status path_policy_open_readonly(
    const char* host_path,
    FILE** out_stream,
    path_identity* out_identity)
{
    wchar_t* wide = NULL;
    HANDLE handle = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION info;
    img_status status;
    DWORD attributes;

    if ((host_path == NULL) || (out_stream == NULL) || (out_identity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    wide = wide_from_utf8(host_path);
    if (wide == NULL) {
        return IMG_STATUS_UNSUPPORTED;
    }
    attributes = GetFileAttributesW(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        status = windows_status_from_error(GetLastError());
        free(wide);
        return status;
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
        free(wide);
        return IMG_STATUS_UNSUPPORTED;
    }
    handle = CreateFileW(
        wide,
        GENERIC_READ | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    free(wide);
    if (handle == INVALID_HANDLE_VALUE) {
        return windows_status_from_error(GetLastError());
    }
    if (!GetFileInformationByHandle(handle, &info)) {
        CloseHandle(handle);
        return IMG_STATUS_IO_ERROR;
    }
    if (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) ||
        ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)) {
        CloseHandle(handle);
        return IMG_STATUS_UNSUPPORTED;
    }
    out_identity->volume = (uint64_t)info.dwVolumeSerialNumber;
    out_identity->file_high = (uint64_t)info.nFileIndexHigh;
    out_identity->file_low = (uint64_t)info.nFileIndexLow;
    {
        int fd;
        FILE* stream;

        SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0U);
        fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
        if (fd == -1) {
            CloseHandle(handle);
            return IMG_STATUS_IO_ERROR;
        }
        stream = _fdopen(fd, "rb");
        if (stream == NULL) {
            _close(fd);
            return IMG_STATUS_IO_ERROR;
        }
        *out_stream = stream;
    }
    return IMG_STATUS_OK;
}

img_status path_policy_stream_identity(
    FILE* stream,
    path_identity* out_identity)
{
    intptr_t handle_value;
    BY_HANDLE_FILE_INFORMATION info;

    if ((stream == NULL) || (out_identity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    handle_value = _get_osfhandle(_fileno(stream));
    if (handle_value == -1) {
        return IMG_STATUS_IO_ERROR;
    }
    if (!GetFileInformationByHandle((HANDLE)handle_value, &info)) {
        return IMG_STATUS_IO_ERROR;
    }
    if (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) ||
        ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    out_identity->volume = (uint64_t)info.dwVolumeSerialNumber;
    out_identity->file_high = (uint64_t)info.nFileIndexHigh;
    out_identity->file_low = (uint64_t)info.nFileIndexLow;
    return IMG_STATUS_OK;
}

#endif

int path_policy_identity_equal(
    const path_identity* left,
    const path_identity* right)
{
    if ((left == NULL) || (right == NULL)) {
        return 0;
    }
    return (left->volume == right->volume) &&
           (left->file_high == right->file_high) &&
           (left->file_low == right->file_low);
}
