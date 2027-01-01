#include "private.h"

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

static img_status discover_plugins(
    char** dir, char*** entries, size_t* count, char* error, size_t error_size)
{
    img_status status;
    char* exe_dir = NULL;
    char** names = NULL;
    size_t name_count = 0U;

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

    *dir = exe_dir;
    *entries = names;
    *count = name_count;
    return IMG_STATUS_OK;
}

img_status mkfs_open_auto_format(
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_instance* out_io,
    img_open_result* out_result,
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

    if (out_result == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->struct_size = (uint32_t)sizeof(*out_result);
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if ((path == NULL) || (path[0] == '\0') || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));

    status = discover_plugins(&exe_dir, &names, &name_count, error, error_size);
    if (status != IMG_STATUS_OK) {
        return status;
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
        out_result,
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
    /* The selected plugin's module is owned by the wrapped img_instance. */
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

img_status mkfs_list_plugins(
    FILE* stream,
    char* error,
    size_t error_size)
{
    char* exe_dir = NULL;
    char** names = NULL;
    size_t name_count = 0U;
    img_status status;
    size_t index;
    int found = 0;

    if (stream == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((error != NULL) && (error_size > 0U)) {
        error[0] = '\0';
    }
    status = discover_plugins(&exe_dir, &names, &name_count, error, error_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = IMG_STATUS_OK;
    (void)fprintf(stream, "plugins in %s:\n", exe_dir);
    for (index = 0U; index < name_count; ++index) {
        char plugin_name[MKFS_FORMAT_NAME_MAX + 1];
        char plugin_error[1024] = {0};
        char* plugin_path;
        mkfs_plugin_module plugin;
        img_status load_status;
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
