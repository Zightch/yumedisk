#include "loader.h"

#include "module.h"

#include <img/img_plugin.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #define MKFS_PLUGIN_SUFFIX ".dll"
#else
    #define MKFS_PLUGIN_SUFFIX ".so"
#endif

#define MKFS_PLUGIN_PREFIX "yumedisk-img."

typedef struct mkfs_plugin_module {
    mkfs_module_handle* module;
    const img_plugin_desc* desc;
    char* path;
    char* name;
} mkfs_plugin_module;

typedef struct loader_io_context {
    img_io inner;
    mkfs_module_handle* module;
} loader_io_context;

static void loader_set_error(char* error, size_t error_size, const char* text)
{
    if ((error != NULL) && (error_size > 0U)) {
        (void)snprintf(error, error_size, "%s", text);
    }
}

static int loader_is_lowercase_name_char(char ch)
{
    return ((ch >= 'a') && (ch <= 'z')) ||
           ((ch >= '0') && (ch <= '9')) ||
           (ch == '_') ||
           (ch == '-');
}

static int loader_validate_name(const char* name, size_t* length_out)
{
    size_t index;
    size_t length;

    if ((name == NULL) || (name[0] == '\0')) {
        return 0;
    }
    length = strlen(name);
    if (length > MKFS_FORMAT_NAME_MAX) {
        return 0;
    }
    if (!(((name[0] >= 'a') && (name[0] <= 'z')) ||
          ((name[0] >= '0') && (name[0] <= '9')))) {
        return 0;
    }
    for (index = 1U; index < length; ++index) {
        if (!loader_is_lowercase_name_char(name[index])) {
            return 0;
        }
    }
    if (length_out != NULL) {
        *length_out = length;
    }
    return 1;
}

mkfs_status mkfs_format_name_normalize(
    const char* input,
    char* output,
    size_t output_size)
{
    size_t index;
    size_t length;

    if ((input == NULL) || (output == NULL) || (output_size == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    length = strlen(input);
    if ((length == 0U) || (length > MKFS_FORMAT_NAME_MAX) || (length >= output_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0U; index < length; ++index) {
        char ch = input[index];

        if ((ch >= 'A') && (ch <= 'Z')) {
            ch = (char)(ch - 'A' + 'a');
        }
        output[index] = ch;
    }
    output[length] = '\0';
    if (!loader_validate_name(output, NULL)) {
        output[0] = '\0';
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return IMG_STATUS_OK;
}

#if defined(_WIN32)
static int loader_ascii_equal_ignore_case(char lhs, char rhs)
{
    if ((lhs >= 'A') && (lhs <= 'Z')) {
        lhs = (char)(lhs - 'A' + 'a');
    }
    if ((rhs >= 'A') && (rhs <= 'Z')) {
        rhs = (char)(rhs - 'A' + 'a');
    }
    return lhs == rhs;
}
#endif

static int loader_prefix_matches(const char* text, size_t text_length, const char* prefix)
{
    size_t index;
    size_t prefix_length = strlen(prefix);

    if (text_length < prefix_length) {
        return 0;
    }
#if defined(_WIN32)
    for (index = 0U; index < prefix_length; ++index) {
        if (!loader_ascii_equal_ignore_case(text[index], prefix[index])) {
            return 0;
        }
    }
#else
    (void)index;
    if (memcmp(text, prefix, prefix_length) != 0) {
        return 0;
    }
#endif
    return 1;
}

static int loader_suffix_matches(const char* text, size_t text_length, const char* suffix)
{
    size_t index;
    size_t suffix_length = strlen(suffix);
    const char* tail;

    if (text_length < suffix_length) {
        return 0;
    }
    tail = text + (text_length - suffix_length);
#if defined(_WIN32)
    for (index = 0U; index < suffix_length; ++index) {
        if (!loader_ascii_equal_ignore_case(tail[index], suffix[index])) {
            return 0;
        }
    }
#else
    (void)index;
    if (memcmp(tail, suffix, suffix_length) != 0) {
        return 0;
    }
#endif
    return 1;
}

static int loader_match_plugin_filename(
    const char* filename,
    char* name_out,
    size_t name_size)
{
    size_t filename_length;
    size_t prefix_length;
    size_t suffix_length;
    size_t name_length;
    char name[MKFS_FORMAT_NAME_MAX + 1];

    if (filename == NULL) {
        return 0;
    }
    filename_length = strlen(filename);
    prefix_length = strlen(MKFS_PLUGIN_PREFIX);
    suffix_length = strlen(MKFS_PLUGIN_SUFFIX);
    if (filename_length <= (prefix_length + suffix_length)) {
        return 0;
    }
    if (!loader_prefix_matches(filename, filename_length, MKFS_PLUGIN_PREFIX) ||
        !loader_suffix_matches(filename, filename_length, MKFS_PLUGIN_SUFFIX)) {
        return 0;
    }
    name_length = filename_length - prefix_length - suffix_length;
    if ((name_length == 0U) || (name_length > MKFS_FORMAT_NAME_MAX)) {
        return 0;
    }
    memcpy(name, filename + prefix_length, name_length);
    name[name_length] = '\0';
    if (!loader_validate_name(name, NULL)) {
        return 0;
    }
    if ((name_out != NULL) && (name_size > name_length)) {
        memcpy(name_out, name, name_length + 1U);
    }
    return 1;
}

static mkfs_status loader_validate_desc(
    mkfs_plugin_module* plugin,
    char* error,
    size_t error_size)
{
    char message[1024];
    const img_plugin_desc* desc;
    uint32_t index;

    desc = plugin->desc;
    if (desc->abi_version != IMG_PLUGIN_ABI_VERSION) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s has ABI version %lu, expected %lu",
            plugin->path,
            (unsigned long)desc->abi_version,
            (unsigned long)IMG_PLUGIN_ABI_VERSION);
        loader_set_error(error, error_size, message);
        return IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH;
    }
    if ((size_t)desc->struct_size != sizeof(img_plugin_desc)) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s has description size %lu, expected %lu",
            plugin->path,
            (unsigned long)desc->struct_size,
            (unsigned long)sizeof(img_plugin_desc));
        loader_set_error(error, error_size, message);
        return IMG_STATUS_PLUGIN_STRUCT_SIZE_MISMATCH;
    }
    if (desc->open == NULL) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s description has no open function",
            plugin->path);
        loader_set_error(error, error_size, message);
        return IMG_STATUS_PLUGIN_LOAD_FAILED;
    }
    if (desc->extension_count > IMG_PLUGIN_EXTENSION_COUNT_MAX) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s declares too many extensions: %lu",
            plugin->path,
            (unsigned long)desc->extension_count);
        loader_set_error(error, error_size, message);
        return IMG_STATUS_PLUGIN_EXTENSION_INVALID;
    }
    if ((desc->extension_count > 0U) && (desc->extensions == NULL)) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s declares %lu extensions with a null list",
            plugin->path,
            (unsigned long)desc->extension_count);
        loader_set_error(error, error_size, message);
        return IMG_STATUS_PLUGIN_EXTENSION_INVALID;
    }
    for (index = 0U; index < desc->extension_count; ++index) {
        const char* extension = desc->extensions[index];
        size_t length;
        size_t position;

        if (extension == NULL) {
            (void)snprintf(
                message,
                sizeof(message),
                "plugin %s declares a null extension at index %lu",
                plugin->path,
                (unsigned long)index);
            loader_set_error(error, error_size, message);
            return IMG_STATUS_PLUGIN_EXTENSION_INVALID;
        }
        length = strlen(extension);
        if ((length < 2U) || (length > IMG_PLUGIN_EXTENSION_MAX) || (extension[0] != '.')) {
            (void)snprintf(
                message,
                sizeof(message),
                "plugin %s declares invalid extension \"%s\"",
                plugin->path,
                extension);
            loader_set_error(error, error_size, message);
            return IMG_STATUS_PLUGIN_EXTENSION_INVALID;
        }
        for (position = 1U; position < length; ++position) {
            char ch = extension[position];

            if (!loader_is_lowercase_name_char(ch)) {
                (void)snprintf(
                    message,
                    sizeof(message),
                    "plugin %s declares invalid extension \"%s\"",
                    plugin->path,
                    extension);
                loader_set_error(error, error_size, message);
                return IMG_STATUS_PLUGIN_EXTENSION_INVALID;
            }
        }
        for (position = 0U; position < (size_t)index; ++position) {
            if (strcmp(desc->extensions[position], extension) == 0) {
                (void)snprintf(
                    message,
                    sizeof(message),
                    "plugin %s declares extension \"%s\" more than once",
                    plugin->path,
                    extension);
                loader_set_error(error, error_size, message);
                return IMG_STATUS_PLUGIN_EXTENSION_INVALID;
            }
        }
    }
    return IMG_STATUS_OK;
}

static mkfs_status loader_load_plugin(
    const char* plugin_path,
    const char* plugin_name,
    mkfs_plugin_module* out_plugin,
    char* error,
    size_t error_size)
{
    char message[1024];
    mkfs_module_handle* module = NULL;
    const img_plugin_desc* desc = NULL;
    img_plugin_entry_fn entry = NULL;
    mkfs_status status;

    memset(out_plugin, 0, sizeof(*out_plugin));
    status = mkfs_module_load(plugin_path, &module, error, error_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    {
        mkfs_module_symbol_fn symbol = mkfs_module_lookup_symbol(module, IMG_PLUGIN_ENTRY_SYMBOL);

        memcpy(&entry, &symbol, sizeof(entry));
    }
    if (entry == NULL) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s does not export %s",
            plugin_path,
            IMG_PLUGIN_ENTRY_SYMBOL);
        loader_set_error(error, error_size, message);
        mkfs_module_unload(module);
        return IMG_STATUS_PLUGIN_ENTRY_MISSING;
    }
    desc = entry();
    if (desc == NULL) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s returned a null description",
            plugin_path);
        loader_set_error(error, error_size, message);
        mkfs_module_unload(module);
        return IMG_STATUS_PLUGIN_LOAD_FAILED;
    }

    out_plugin->module = module;
    out_plugin->desc = desc;
    out_plugin->path = (char*)malloc(strlen(plugin_path) + 1U);
    out_plugin->name = (char*)malloc(strlen(plugin_name) + 1U);
    if ((out_plugin->path == NULL) || (out_plugin->name == NULL)) {
        free(out_plugin->path);
        free(out_plugin->name);
        memset(out_plugin, 0, sizeof(*out_plugin));
        mkfs_module_unload(module);
        return IMG_STATUS_NO_MEMORY;
    }
    strcpy(out_plugin->path, plugin_path);
    strcpy(out_plugin->name, plugin_name);

    status = loader_validate_desc(out_plugin, error, error_size);
    if (status != IMG_STATUS_OK) {
        mkfs_module_unload(out_plugin->module);
        free(out_plugin->path);
        free(out_plugin->name);
        memset(out_plugin, 0, sizeof(*out_plugin));
        return status;
    }
    return IMG_STATUS_OK;
}

static void loader_free_plugin(mkfs_plugin_module* plugin)
{
    if (plugin == NULL) {
        return;
    }
    if (plugin->module != NULL) {
        mkfs_module_unload(plugin->module);
    }
    free(plugin->path);
    free(plugin->name);
    memset(plugin, 0, sizeof(*plugin));
}

static img_status loader_io_read_at(img_io* io, uint64_t offset, void* data, size_t length)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_read_at(&context->inner, offset, data, length);
}

static img_status loader_io_write_at(img_io* io, uint64_t offset, const void* data, size_t length)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_write_at(&context->inner, offset, data, length);
}

static img_status loader_io_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_fill_range(&context->inner, offset, length, value);
}

static img_status loader_io_resize(img_io* io, uint64_t size_bytes)
{
    loader_io_context* context = (loader_io_context*)io->context;
    img_status status;

    status = img_io_resize(&context->inner, size_bytes);
    if (status == IMG_STATUS_OK) {
        io->size_bytes = context->inner.size_bytes;
    }
    return status;
}

static img_status loader_io_flush(img_io* io)
{
    loader_io_context* context = (loader_io_context*)io->context;

    return img_io_flush(&context->inner);
}

static void loader_io_close(img_io* io)
{
    loader_io_context* context;

    if (io == NULL) {
        return;
    }
    context = (loader_io_context*)io->context;
    if (context != NULL) {
        img_io_close(&context->inner);
        mkfs_module_unload(context->module);
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

static mkfs_status loader_open_with_plugin(
    mkfs_plugin_module* plugin,
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_io* out_io,
    char* error,
    size_t error_size)
{
    img_open_request request;
    img_io inner_io;
    loader_io_context* context;
    img_status status;
    char message[1024];

    memset(&request, 0, sizeof(request));
    request.path = path;
    request.open_flags = open_flags;
    request.sector_size = sector_size;
    request.create_size_bytes = create_size_bytes;
    memset(&inner_io, 0, sizeof(inner_io));

    status = plugin->desc->open(&request, &inner_io);
    if (status != IMG_STATUS_OK) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s open failed for %s: %s",
            plugin->name,
            path,
            img_status_string(status));
        loader_set_error(error, error_size, message);
        if (inner_io.close != NULL) {
            img_io_close(&inner_io);
        }
        return status;
    }
    if ((inner_io.read_at == NULL) || (inner_io.write_at == NULL) ||
        (inner_io.fill_range == NULL) || (inner_io.resize == NULL) ||
        (inner_io.flush == NULL) || (inner_io.close == NULL)) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin %s returned an incomplete img_io for %s",
            plugin->name,
            path);
        loader_set_error(error, error_size, message);
        if (inner_io.close != NULL) {
            img_io_close(&inner_io);
        }
        return IMG_STATUS_PLUGIN_LOAD_FAILED;
    }

    context = (loader_io_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        img_io_close(&inner_io);
        return IMG_STATUS_NO_MEMORY;
    }
    context->inner = inner_io;
    context->module = plugin->module;

    memset(out_io, 0, sizeof(*out_io));
    out_io->context = context;
    out_io->size_bytes = inner_io.size_bytes;
    out_io->read_at = loader_io_read_at;
    out_io->write_at = loader_io_write_at;
    out_io->fill_range = loader_io_fill_range;
    out_io->resize = loader_io_resize;
    out_io->flush = loader_io_flush;
    out_io->close = loader_io_close;
    return IMG_STATUS_OK;
}

static mkfs_status loader_build_plugin_path(
    const char* name,
    char** out_path,
    char* error,
    size_t error_size)
{
    char* exe_dir = NULL;
    char* filename = NULL;
    char* path = NULL;
    size_t name_length;
    size_t filename_size;
    mkfs_status status;

    status = mkfs_module_get_executable_dir(&exe_dir);
    if (status != IMG_STATUS_OK) {
        loader_set_error(error, error_size, "cannot determine executable directory");
        return status;
    }
    name_length = strlen(name);
    filename_size = strlen(MKFS_PLUGIN_PREFIX) + name_length + strlen(MKFS_PLUGIN_SUFFIX) + 1U;
    filename = (char*)malloc(filename_size);
    if (filename == NULL) {
        mkfs_module_free_string(exe_dir);
        return IMG_STATUS_NO_MEMORY;
    }
    (void)snprintf(filename, filename_size, "%s%s%s", MKFS_PLUGIN_PREFIX, name, MKFS_PLUGIN_SUFFIX);
    path = mkfs_module_join_path(exe_dir, filename);
    mkfs_module_free_string(exe_dir);
    free(filename);
    if (path == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    *out_path = path;
    return IMG_STATUS_OK;
}

mkfs_status mkfs_open_explicit_format(
    const char* format_name,
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_io* out_io,
    char* error,
    size_t error_size)
{
    char normalized[MKFS_FORMAT_NAME_MAX + 1];
    char* plugin_path = NULL;
    mkfs_plugin_module plugin;
    img_status status;
    char message[1024];

    if ((path == NULL) || (path[0] == '\0') || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));
    memset(&plugin, 0, sizeof(plugin));

    status = mkfs_format_name_normalize(format_name, normalized, sizeof(normalized));
    if (status != IMG_STATUS_OK) {
        (void)snprintf(
            message,
            sizeof(message),
            "invalid format name \"%s\"",
            (format_name != NULL) ? format_name : "");
        loader_set_error(error, error_size, message);
        return status;
    }
    status = loader_build_plugin_path(normalized, &plugin_path, error, error_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (!mkfs_module_path_is_file(plugin_path)) {
        (void)snprintf(
            message,
            sizeof(message),
            "plugin file not found: %s",
            plugin_path);
        loader_set_error(error, error_size, message);
        mkfs_module_free_string(plugin_path);
        return IMG_STATUS_PLUGIN_NOT_FOUND;
    }
    status = loader_load_plugin(plugin_path, normalized, &plugin, error, error_size);
    if (status != IMG_STATUS_OK) {
        mkfs_module_free_string(plugin_path);
        return status;
    }
    status = loader_open_with_plugin(
        &plugin,
        path,
        open_flags,
        sector_size,
        create_size_bytes,
        out_io,
        error,
        error_size);
    if (status != IMG_STATUS_OK) {
        loader_free_plugin(&plugin);
        mkfs_module_free_string(plugin_path);
        return status;
    }
    plugin.module = NULL;
    loader_free_plugin(&plugin);
    mkfs_module_free_string(plugin_path);
    return IMG_STATUS_OK;
}

typedef struct loader_extension_entry {
    const char* extension;
    mkfs_plugin_module* plugin;
} loader_extension_entry;

static const char* loader_path_basename(const char* path)
{
    const char* base = path;
    const char* cursor;

    for (cursor = path; *cursor != '\0'; ++cursor) {
        if ((*cursor == '/') || (*cursor == '\\')) {
            base = cursor + 1;
        }
    }
    return base;
}

static int loader_extract_target_extension(
    const char* path,
    char* extension_out,
    size_t extension_size)
{
    const char* base = loader_path_basename(path);
    const char* dot = strrchr(base, '.');
    size_t length;
    size_t index;

    if ((dot == NULL) || (dot[1] == '\0')) {
        return 0;
    }
    length = strlen(dot);
    if ((length < 2U) || (length > IMG_PLUGIN_EXTENSION_MAX) || (length >= extension_size)) {
        return 0;
    }
    for (index = 0U; index < length; ++index) {
        char ch = dot[index];

        if ((ch >= 'A') && (ch <= 'Z')) {
            ch = (char)(ch - 'A' + 'a');
        }
        extension_out[index] = ch;
    }
    extension_out[length] = '\0';
    return 1;
}

static int loader_path_has_suffix(const char* path)
{
    const char* base = loader_path_basename(path);
    const char* dot = strrchr(base, '.');

    return (dot != NULL) && (dot[1] != '\0');
}

static int loader_compare_names(const void* lhs, const void* rhs)
{
    const char* const* left = (const char* const*)lhs;
    const char* const* right = (const char* const*)rhs;

    return strcmp(*left, *right);
}

mkfs_status mkfs_open_auto_format(
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_io* out_io,
    char* error,
    size_t error_size)
{
    char* exe_dir = NULL;
    char** names = NULL;
    size_t name_count = 0U;
    mkfs_plugin_module* plugins = NULL;
    size_t plugin_count = 0U;
    loader_extension_entry* extensions = NULL;
    size_t extension_count = 0U;
    char target_extension[IMG_PLUGIN_EXTENSION_MAX + 1];
    char message[1024];
    mkfs_plugin_module* selected = NULL;
    img_status status;
    size_t index;

    if ((path == NULL) || (path[0] == '\0') || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));

    status = mkfs_module_get_executable_dir(&exe_dir);
    if (status != IMG_STATUS_OK) {
        loader_set_error(error, error_size, "cannot determine executable directory");
        return status;
    }
    status = mkfs_module_list_directory(exe_dir, &names, &name_count, error, error_size);
    if (status != IMG_STATUS_OK) {
        mkfs_module_free_string(exe_dir);
        return status;
    }
    if (name_count > 1U) {
        qsort(names, name_count, sizeof(char*), loader_compare_names);
    }

    plugins = (mkfs_plugin_module*)calloc(name_count, sizeof(mkfs_plugin_module));
    if ((name_count > 0U) && (plugins == NULL)) {
        mkfs_module_free_directory(names, name_count);
        mkfs_module_free_string(exe_dir);
        return IMG_STATUS_NO_MEMORY;
    }
    extensions = (loader_extension_entry*)calloc(
        name_count * (size_t)IMG_PLUGIN_EXTENSION_COUNT_MAX,
        sizeof(loader_extension_entry));
    if ((name_count > 0U) && (extensions == NULL)) {
        free(plugins);
        mkfs_module_free_directory(names, name_count);
        mkfs_module_free_string(exe_dir);
        return IMG_STATUS_NO_MEMORY;
    }

    for (index = 0U; index < name_count; ++index) {
        char plugin_name[MKFS_FORMAT_NAME_MAX + 1];
        char* plugin_path;

        if (!loader_match_plugin_filename(names[index], plugin_name, sizeof(plugin_name))) {
            continue;
        }
        plugin_path = mkfs_module_join_path(exe_dir, names[index]);
        if (plugin_path == NULL) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
        status = loader_load_plugin(
            plugin_path,
            plugin_name,
            &plugins[plugin_count],
            error,
            error_size);
        mkfs_module_free_string(plugin_path);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        plugin_count += 1U;
    }

    for (index = 0U; index < plugin_count; ++index) {
        const img_plugin_desc* desc = plugins[index].desc;
        uint32_t extension_index;

        for (extension_index = 0U; extension_index < desc->extension_count; ++extension_index) {
            const char* extension = desc->extensions[extension_index];
            size_t existing_index;

            for (existing_index = 0U; existing_index < extension_count; ++existing_index) {
                if (strcmp(extensions[existing_index].extension, extension) == 0) {
                    (void)snprintf(
                        message,
                        sizeof(message),
                        "extension %s is declared by both %s and %s",
                        extension,
                        extensions[existing_index].plugin->path,
                        plugins[index].path);
                    loader_set_error(error, error_size, message);
                    status = IMG_STATUS_PLUGIN_EXTENSION_CONFLICT;
                    goto cleanup;
                }
            }
            extensions[extension_count].extension = extension;
            extensions[extension_count].plugin = &plugins[index];
            extension_count += 1U;
        }
    }

    if (plugin_count == 0U) {
        (void)snprintf(
            message,
            sizeof(message),
            "no plugin files found in %s; use --format <name> to select a plugin",
            exe_dir);
        loader_set_error(error, error_size, message);
        status = IMG_STATUS_PLUGIN_NO_MATCH;
        goto cleanup;
    }
    if (!loader_path_has_suffix(path)) {
        for (index = 0U; index < plugin_count; ++index) {
            if (strcmp(plugins[index].name, "raw") == 0) {
                selected = &plugins[index];
                break;
            }
        }
        if (selected == NULL) {
            (void)snprintf(
                message,
                sizeof(message),
                "target path %s has no suffix and plugin raw is not available; use --format <name> to select a plugin",
                path);
            loader_set_error(error, error_size, message);
            status = IMG_STATUS_PLUGIN_NO_MATCH;
            goto cleanup;
        }
    } else if (!loader_extract_target_extension(path, target_extension, sizeof(target_extension))) {
        (void)snprintf(
            message,
            sizeof(message),
            "target path %s has no recognized extension; use --format <name> to select a plugin",
            path);
        loader_set_error(error, error_size, message);
        status = IMG_STATUS_PLUGIN_NO_MATCH;
        goto cleanup;
    } else {
        for (index = 0U; index < extension_count; ++index) {
            if (strcmp(extensions[index].extension, target_extension) == 0) {
                selected = extensions[index].plugin;
                break;
            }
        }
        if (selected == NULL) {
            (void)snprintf(
                message,
                sizeof(message),
                "no plugin declares extension %s for %s; use --format <name> to select a plugin",
                target_extension,
                path);
            loader_set_error(error, error_size, message);
            status = IMG_STATUS_PLUGIN_NO_MATCH;
            goto cleanup;
        }
    }

    status = loader_open_with_plugin(
        selected,
        path,
        open_flags,
        sector_size,
        create_size_bytes,
        out_io,
        error,
        error_size);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }

    for (index = 0U; index < plugin_count; ++index) {
        if (&plugins[index] != selected) {
            loader_free_plugin(&plugins[index]);
        }
    }
    /* The selected plugin's module is owned by the wrapped img_io. */
    selected->module = NULL;
    loader_free_plugin(selected);
    free(extensions);
    free(plugins);
    mkfs_module_free_directory(names, name_count);
    mkfs_module_free_string(exe_dir);
    return IMG_STATUS_OK;

cleanup:
    for (index = 0U; index < plugin_count; ++index) {
        loader_free_plugin(&plugins[index]);
    }
    free(extensions);
    free(plugins);
    mkfs_module_free_directory(names, name_count);
    mkfs_module_free_string(exe_dir);
    return status;
}

mkfs_status mkfs_list_plugins(
    FILE* stream,
    char* error,
    size_t error_size)
{
    char* exe_dir = NULL;
    char** names = NULL;
    size_t name_count = 0U;
    mkfs_status status;
    size_t index;
    int found = 0;

    if (stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((error != NULL) && (error_size > 0U)) {
        error[0] = '\0';
    }
    status = mkfs_module_get_executable_dir(&exe_dir);
    if (status != IMG_STATUS_OK) {
        loader_set_error(error, error_size, "cannot determine executable directory");
        return status;
    }
    status = mkfs_module_list_directory(
        exe_dir,
        &names,
        &name_count,
        error,
        error_size);
    if (status != IMG_STATUS_OK) {
        mkfs_module_free_string(exe_dir);
        return status;
    }
    if (name_count > 1U) {
        qsort(names, name_count, sizeof(char*), loader_compare_names);
    }

    status = IMG_STATUS_OK;
    (void)fprintf(stream, "plugins in %s:\n", exe_dir);
    for (index = 0U; index < name_count; ++index) {
        char plugin_name[MKFS_FORMAT_NAME_MAX + 1];
        char plugin_error[1024] = {0};
        char* plugin_path;
        mkfs_plugin_module plugin;
        mkfs_status load_status;
        uint32_t extension_index;

        if (!loader_match_plugin_filename(names[index], plugin_name, sizeof(plugin_name))) {
            continue;
        }
        found = 1;
        plugin_path = mkfs_module_join_path(exe_dir, names[index]);
        if (plugin_path == NULL) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
        load_status = loader_load_plugin(
            plugin_path,
            plugin_name,
            &plugin,
            plugin_error,
            sizeof(plugin_error));
        mkfs_module_free_string(plugin_path);
        if (load_status == IMG_STATUS_OK) {
            (void)fprintf(stream, "  %s  format=%s  extensions=", names[index], plugin_name);
            if (plugin.desc->extension_count == 0U) {
                (void)fprintf(stream, "(none)");
            } else {
                for (extension_index = 0U;
                     extension_index < plugin.desc->extension_count;
                     ++extension_index) {
                    if (extension_index > 0U) {
                        (void)fprintf(stream, ",");
                    }
                    (void)fprintf(stream, "%s", plugin.desc->extensions[extension_index]);
                }
            }
            (void)fprintf(stream, "\n");
            loader_free_plugin(&plugin);
        } else {
            (void)fprintf(
                stream,
                "  %s  format=%s  error=%s",
                names[index],
                plugin_name,
                img_status_string(load_status));
            if (plugin_error[0] != '\0') {
                (void)fprintf(stream, ": %s", plugin_error);
            }
            (void)fprintf(stream, "\n");
        }
    }
    if (found == 0) {
        (void)fprintf(stream, "  (no plugins found)\n");
    }

cleanup:
    mkfs_module_free_directory(names, name_count);
    mkfs_module_free_string(exe_dir);
    return status;
}
