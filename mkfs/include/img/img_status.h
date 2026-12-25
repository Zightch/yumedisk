#ifndef YUMEDISK_IMG_STATUS_H
#define YUMEDISK_IMG_STATUS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum img_status {
    IMG_STATUS_OK = 0,
    IMG_STATUS_USAGE = 1,
    IMG_STATUS_INVALID_ARGUMENT = 2,
    IMG_STATUS_NOT_FOUND = 3,
    IMG_STATUS_ALREADY_EXISTS = 4,
    IMG_STATUS_IO_ERROR = 5,
    IMG_STATUS_UNSUPPORTED = 6,
    IMG_STATUS_LAYOUT_ERROR = 7,
    IMG_STATUS_NO_MEMORY = 8,
    IMG_STATUS_NOT_IMPLEMENTED = 9,
    IMG_STATUS_ABORTED = 10,
    IMG_STATUS_PLUGIN_NOT_FOUND = 11,
    IMG_STATUS_PLUGIN_LOAD_FAILED = 12,
    IMG_STATUS_PLUGIN_ENTRY_MISSING = 13,
    IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH = 14,
    IMG_STATUS_PLUGIN_STRUCT_SIZE_MISMATCH = 15,
    IMG_STATUS_PLUGIN_EXTENSION_INVALID = 16,
    IMG_STATUS_PLUGIN_EXTENSION_CONFLICT = 17,
    IMG_STATUS_PLUGIN_NO_MATCH = 18
} img_status;

static inline const char* img_status_string(img_status status)
{
    switch (status) {
    case IMG_STATUS_OK:
        return "ok";
    case IMG_STATUS_USAGE:
        return "usage";
    case IMG_STATUS_INVALID_ARGUMENT:
        return "invalid-argument";
    case IMG_STATUS_NOT_FOUND:
        return "not-found";
    case IMG_STATUS_ALREADY_EXISTS:
        return "already-exists";
    case IMG_STATUS_IO_ERROR:
        return "io-error";
    case IMG_STATUS_UNSUPPORTED:
        return "unsupported";
    case IMG_STATUS_LAYOUT_ERROR:
        return "layout-error";
    case IMG_STATUS_NO_MEMORY:
        return "no-memory";
    case IMG_STATUS_NOT_IMPLEMENTED:
        return "not-implemented";
    case IMG_STATUS_ABORTED:
        return "aborted";
    case IMG_STATUS_PLUGIN_NOT_FOUND:
        return "plugin-not-found";
    case IMG_STATUS_PLUGIN_LOAD_FAILED:
        return "plugin-load-failed";
    case IMG_STATUS_PLUGIN_ENTRY_MISSING:
        return "plugin-entry-missing";
    case IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH:
        return "plugin-abi-version-mismatch";
    case IMG_STATUS_PLUGIN_STRUCT_SIZE_MISMATCH:
        return "plugin-struct-size-mismatch";
    case IMG_STATUS_PLUGIN_EXTENSION_INVALID:
        return "plugin-extension-invalid";
    case IMG_STATUS_PLUGIN_EXTENSION_CONFLICT:
        return "plugin-extension-conflict";
    case IMG_STATUS_PLUGIN_NO_MATCH:
        return "plugin-no-match";
    default:
        return "unknown";
    }
}

#ifdef __cplusplus
}
#endif

#endif
