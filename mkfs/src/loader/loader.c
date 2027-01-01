#include "private.h"

void loader_set_error(char* error, size_t error_size, const char* text)
{
    if ((error != NULL) && (error_size > 0U)) {
        (void)snprintf(error, error_size, "%s", text);
    }
}

static img_status loader_build_plugin_path(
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
    img_status status;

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

img_status mkfs_open_explicit_format(
    const char* format_name,
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_instance* out_io,
    img_open_result* out_result,
    char* error,
    size_t error_size)
{
    char normalized[MKFS_FORMAT_NAME_MAX + 1];
    char* plugin_path = NULL;
    mkfs_plugin_module plugin;
    img_status status;
    char message[1024];

    if (out_result == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->struct_size = (uint32_t)sizeof(*out_result);
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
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
    if (strcmp(normalized, "auto") == 0) {
        (void)snprintf(
            message,
            sizeof(message),
            "format name \"%s\" is reserved for automatic selection",
            normalized);
        loader_set_error(error, error_size, message);
        return IMG_STATUS_INVALID_ARGUMENT;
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
        out_result,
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
