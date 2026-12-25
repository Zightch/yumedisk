#include "module.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <wchar.h>
    #include <windows.h>
#else
    #include <dirent.h>
    #include <dlfcn.h>
    #include <sys/stat.h>
    #include <sys/types.h>
    #include <unistd.h>
#endif

#if defined(_WIN32)
    #ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
        #define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100U
    #endif
    #ifndef LOAD_LIBRARY_SEARCH_APPLICATION_DIR
        #define LOAD_LIBRARY_SEARCH_APPLICATION_DIR 0x00000200U
    #endif
    #ifndef LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
        #define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000U
    #endif
#endif

struct mkfs_module_handle {
#if defined(_WIN32)
    HMODULE handle;
#else
    void* handle;
#endif
};

static void set_error(char* error, size_t error_size, const char* text)
{
    if ((error != NULL) && (error_size > 0U)) {
        (void)snprintf(error, error_size, "%s", text);
    }
}

#if defined(_WIN32)
static wchar_t* utf8_to_wide(const char* text)
{
    int length;
    wchar_t* wide;

    if (text == NULL) {
        return NULL;
    }
    length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    if (length <= 0) {
        return NULL;
    }
    wide = (wchar_t*)malloc((size_t)length * sizeof(wchar_t));
    if (wide == NULL) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, length) != length) {
        free(wide);
        return NULL;
    }
    return wide;
}

static char* wide_to_utf8(const wchar_t* text)
{
    int length;
    char* utf8;

    if (text == NULL) {
        return NULL;
    }
    length = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (length <= 0) {
        return NULL;
    }
    utf8 = (char*)malloc((size_t)length);
    if (utf8 == NULL) {
        return NULL;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, length, NULL, NULL) != length) {
        free(utf8);
        return NULL;
    }
    return utf8;
}
#endif

mkfs_status mkfs_module_get_executable_dir(char** out_dir)
{
    if (out_dir == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_dir = NULL;

#if defined(_WIN32)
    {
        DWORD capacity = 256U;
        wchar_t* buffer = NULL;
        DWORD length;
        wchar_t* separator;
        char* utf8;

        for (;;) {
            wchar_t* grown = (wchar_t*)realloc(buffer, (size_t)capacity * sizeof(wchar_t));

            if (grown == NULL) {
                free(buffer);
                return IMG_STATUS_NO_MEMORY;
            }
            buffer = grown;
            length = GetModuleFileNameW(NULL, buffer, capacity);
            if (length == 0U) {
                free(buffer);
                return IMG_STATUS_IO_ERROR;
            }
            if (length < capacity) {
                break;
            }
            if (capacity > 32768U) {
                free(buffer);
                return IMG_STATUS_IO_ERROR;
            }
            capacity *= 2U;
        }
        buffer[length] = L'\0';
        separator = wcsrchr(buffer, L'\\');
        if (separator == NULL) {
            separator = wcsrchr(buffer, L'/');
        }
        if (separator == NULL) {
            free(buffer);
            *out_dir = (char*)malloc(2U);
            if (*out_dir == NULL) {
                return IMG_STATUS_NO_MEMORY;
            }
            (*out_dir)[0] = '.';
            (*out_dir)[1] = '\0';
            return IMG_STATUS_OK;
        }
        *separator = L'\0';
        utf8 = wide_to_utf8(buffer);
        free(buffer);
        if (utf8 == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        *out_dir = utf8;
        return IMG_STATUS_OK;
    }
#else
    {
        size_t capacity = 256U;
        char* buffer = NULL;
        ssize_t length;
        char* separator;

        for (;;) {
            char* grown = (char*)realloc(buffer, capacity);

            if (grown == NULL) {
                free(buffer);
                return IMG_STATUS_NO_MEMORY;
            }
            buffer = grown;
            length = readlink("/proc/self/exe", buffer, capacity - 1U);
            if (length < 0) {
                free(buffer);
                return IMG_STATUS_IO_ERROR;
            }
            if ((size_t)length < (capacity - 1U)) {
                buffer[length] = '\0';
                break;
            }
            if (capacity > 65536U) {
                free(buffer);
                return IMG_STATUS_IO_ERROR;
            }
            capacity *= 2U;
        }
        separator = strrchr(buffer, '/');
        if (separator == NULL) {
            free(buffer);
            *out_dir = (char*)malloc(2U);
            if (*out_dir == NULL) {
                return IMG_STATUS_NO_MEMORY;
            }
            (*out_dir)[0] = '.';
            (*out_dir)[1] = '\0';
            return IMG_STATUS_OK;
        }
        *separator = '\0';
        *out_dir = buffer;
        return IMG_STATUS_OK;
    }
#endif
}

char* mkfs_module_join_path(const char* dir, const char* name)
{
    size_t dir_length;
    size_t name_length;
    size_t total;
    char* path;

    if ((dir == NULL) || (name == NULL)) {
        return NULL;
    }
    dir_length = strlen(dir);
    name_length = strlen(name);
    total = dir_length + 1U + name_length + 1U;
    path = (char*)malloc(total);
    if (path == NULL) {
        return NULL;
    }
    memcpy(path, dir, dir_length);
#if defined(_WIN32)
    path[dir_length] = '\\';
#else
    path[dir_length] = '/';
#endif
    memcpy(path + dir_length + 1U, name, name_length);
    path[dir_length + 1U + name_length] = '\0';
    return path;
}

int mkfs_module_path_is_file(const char* path)
{
    if ((path == NULL) || (path[0] == '\0')) {
        return 0;
    }
#if defined(_WIN32)
    {
        wchar_t* wide = utf8_to_wide(path);
        DWORD attributes;

        if (wide == NULL) {
            return 0;
        }
        attributes = GetFileAttributesW(wide);
        free(wide);
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            return 0;
        }
        return ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U) ? 1 : 0;
    }
#else
    {
        struct stat info;

        if (stat(path, &info) != 0) {
            return 0;
        }
        return S_ISREG(info.st_mode) ? 1 : 0;
    }
#endif
}

void mkfs_module_free_string(char* text)
{
    free(text);
}

mkfs_status mkfs_module_list_directory(
    const char* dir,
    char*** out_names,
    size_t* out_count,
    char* error,
    size_t error_size)
{
    if ((dir == NULL) || (out_names == NULL) || (out_count == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_names = NULL;
    *out_count = 0U;

#if defined(_WIN32)
    {
        char* pattern;
        wchar_t* wide_pattern;
        WIN32_FIND_DATAW data;
        HANDLE find_handle;
        char** names = NULL;
        size_t count = 0U;
        size_t capacity = 0U;

        pattern = mkfs_module_join_path(dir, "*");
        if (pattern == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        wide_pattern = utf8_to_wide(pattern);
        free(pattern);
        if (wide_pattern == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        find_handle = FindFirstFileW(wide_pattern, &data);
        free(wide_pattern);
        if (find_handle == INVALID_HANDLE_VALUE) {
            set_error(error, error_size, "cannot list plugin directory");
            return IMG_STATUS_IO_ERROR;
        }
        do {
            char* name;

            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
                continue;
            }
            name = wide_to_utf8(data.cFileName);
            if (name == NULL) {
                FindClose(find_handle);
                mkfs_module_free_directory(names, count);
                return IMG_STATUS_NO_MEMORY;
            }
            if (count == capacity) {
                size_t new_capacity = (capacity == 0U) ? 16U : (capacity * 2U);
                char** grown = (char**)realloc(names, new_capacity * sizeof(char*));

                if (grown == NULL) {
                    free(name);
                    FindClose(find_handle);
                    mkfs_module_free_directory(names, count);
                    return IMG_STATUS_NO_MEMORY;
                }
                names = grown;
                capacity = new_capacity;
            }
            names[count] = name;
            count += 1U;
        } while (FindNextFileW(find_handle, &data) != 0);
        FindClose(find_handle);
        *out_names = names;
        *out_count = count;
        return IMG_STATUS_OK;
    }
#else
    {
        DIR* directory;
        struct dirent* entry;
        char** names = NULL;
        size_t count = 0U;
        size_t capacity = 0U;

        directory = opendir(dir);
        if (directory == NULL) {
            set_error(error, error_size, "cannot list plugin directory");
            return IMG_STATUS_IO_ERROR;
        }
        while ((entry = readdir(directory)) != NULL) {
            char* path;
            struct stat info;
            char* name;

            if ((strcmp(entry->d_name, ".") == 0) || (strcmp(entry->d_name, "..") == 0)) {
                continue;
            }
            path = mkfs_module_join_path(dir, entry->d_name);
            if (path == NULL) {
                closedir(directory);
                mkfs_module_free_directory(names, count);
                return IMG_STATUS_NO_MEMORY;
            }
            if ((stat(path, &info) != 0) || !S_ISREG(info.st_mode)) {
                free(path);
                continue;
            }
            free(path);
            name = (char*)malloc(strlen(entry->d_name) + 1U);
            if (name == NULL) {
                closedir(directory);
                mkfs_module_free_directory(names, count);
                return IMG_STATUS_NO_MEMORY;
            }
            strcpy(name, entry->d_name);
            if (count == capacity) {
                size_t new_capacity = (capacity == 0U) ? 16U : (capacity * 2U);
                char** grown = (char**)realloc(names, new_capacity * sizeof(char*));

                if (grown == NULL) {
                    free(name);
                    closedir(directory);
                    mkfs_module_free_directory(names, count);
                    return IMG_STATUS_NO_MEMORY;
                }
                names = grown;
                capacity = new_capacity;
            }
            names[count] = name;
            count += 1U;
        }
        closedir(directory);
        *out_names = names;
        *out_count = count;
        return IMG_STATUS_OK;
    }
#endif
}

void mkfs_module_free_directory(char** names, size_t count)
{
    size_t index;

    if (names == NULL) {
        return;
    }
    for (index = 0U; index < count; ++index) {
        free(names[index]);
    }
    free(names);
}

mkfs_status mkfs_module_load(
    const char* absolute_path,
    mkfs_module_handle** out_module,
    char* error,
    size_t error_size)
{
    mkfs_module_handle* module;

    if ((absolute_path == NULL) || (out_module == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_module = NULL;

#if defined(_WIN32)
    {
        wchar_t* wide_path = utf8_to_wide(absolute_path);
        HMODULE handle;
        DWORD last_error;

        if (wide_path == NULL) {
            set_error(error, error_size, "invalid UTF-8 plugin path");
            return IMG_STATUS_PLUGIN_LOAD_FAILED;
        }
        handle = LoadLibraryExW(
            wide_path,
            NULL,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        last_error = GetLastError();
        free(wide_path);
        if (handle == NULL) {
            char message[512];

            (void)snprintf(
                message,
                sizeof(message),
                "LoadLibraryExW failed for %s (error %lu)",
                absolute_path,
                (unsigned long)last_error);
            set_error(error, error_size, message);
            return IMG_STATUS_PLUGIN_LOAD_FAILED;
        }
        module = (mkfs_module_handle*)malloc(sizeof(*module));
        if (module == NULL) {
            FreeLibrary(handle);
            return IMG_STATUS_NO_MEMORY;
        }
        module->handle = handle;
        *out_module = module;
        return IMG_STATUS_OK;
    }
#else
    {
        void* handle;
        const char* load_error;

        (void)dlerror();
        handle = dlopen(absolute_path, RTLD_NOW | RTLD_LOCAL);
        load_error = dlerror();
        if (handle == NULL) {
            char message[1024];

            (void)snprintf(
                message,
                sizeof(message),
                "dlopen failed for %s: %s",
                absolute_path,
                (load_error != NULL) ? load_error : "unknown error");
            set_error(error, error_size, message);
            return IMG_STATUS_PLUGIN_LOAD_FAILED;
        }
        module = (mkfs_module_handle*)malloc(sizeof(*module));
        if (module == NULL) {
            dlclose(handle);
            return IMG_STATUS_NO_MEMORY;
        }
        module->handle = handle;
        *out_module = module;
        return IMG_STATUS_OK;
    }
#endif
}

mkfs_module_symbol_fn mkfs_module_lookup_symbol(mkfs_module_handle* module, const char* symbol_name)
{
    if ((module == NULL) || (symbol_name == NULL)) {
        return NULL;
    }
#if defined(_WIN32)
    {
        FARPROC address = GetProcAddress(module->handle, symbol_name);
        mkfs_module_symbol_fn function = NULL;

        memcpy(&function, &address, sizeof(function));
        return function;
    }
#else
    {
        void* symbol;
        mkfs_module_symbol_fn function = NULL;

        (void)dlerror();
        symbol = dlsym(module->handle, symbol_name);
        if (dlerror() != NULL) {
            return NULL;
        }
        memcpy(&function, &symbol, sizeof(function));
        return function;
    }
#endif
}

void mkfs_module_unload(mkfs_module_handle* module)
{
    if (module == NULL) {
        return;
    }
#if defined(_WIN32)
    if (module->handle != NULL) {
        FreeLibrary(module->handle);
    }
#else
    if (module->handle != NULL) {
        dlclose(module->handle);
    }
#endif
    free(module);
}
