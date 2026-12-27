#include "private.h"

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

int loader_match_plugin_filename(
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
    {
        /* Reserved format names are matched after ASCII-lowercasing the format
         * part, so yumedisk-img.auto / .AUTO / .AuTo are all skipped. */
        char folded[MKFS_FORMAT_NAME_MAX + 1];
        size_t index;

        for (index = 0U; index < name_length; ++index) {
            char ch = name[index];

            if ((ch >= 'A') && (ch <= 'Z')) {
                ch = (char)(ch - 'A' + 'a');
            }
            folded[index] = ch;
        }
        folded[name_length] = '\0';
        if (strcmp(folded, "auto") == 0) {
            return 0;
        }
    }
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

mkfs_status loader_load_plugin(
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

void loader_free_plugin(mkfs_plugin_module* plugin)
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
