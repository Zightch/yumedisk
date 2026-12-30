#ifndef YUMEDISK_IMG_PLUGIN_H
#define YUMEDISK_IMG_PLUGIN_H

#include "img_io.h"
#include "img_status.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IMG_PLUGIN_ABI_VERSION 2u
#define IMG_PLUGIN_ENTRY_SYMBOL "yumedisk_img_plugin_entry"
#define IMG_PLUGIN_EXTENSION_MAX 32u
#define IMG_PLUGIN_EXTENSION_COUNT_MAX 64u

typedef enum img_open_flags {
    IMG_OPEN_FLAG_NONE = 0,
    IMG_OPEN_FLAG_OPEN_EXISTING = 1u << 0,
    IMG_OPEN_FLAG_ALLOW_CREATE = 1u << 1,
    IMG_OPEN_FLAG_MUST_CREATE = 1u << 2,
    IMG_OPEN_FLAG_READ_ONLY = 1u << 3,
    IMG_OPEN_FLAG_SAFE_REPAIR = 1u << 4
} img_open_flags;

/*
 * Open parameters passed from mkfs to a format plugin.  path is UTF-8.
 * sector_size is the requested partition/filesystem sector size; 0 means the
 * plugin default.  create_size_bytes is the logical disk capacity requested
 * for a newly created image.  reserved and reserved_size are zero in ABI
 * version 2 and are kept for future extensions.
 */
typedef struct img_open_request {
    const char* path;
    uint32_t open_flags;
    uint32_t sector_size;
    uint64_t create_size_bytes;
    const void* reserved;
    uint64_t reserved_size;
} img_open_request;

typedef enum img_image_state {
    IMG_IMAGE_STATE_UNKNOWN = 0,
    IMG_IMAGE_STATE_CLEAN = 1,
    IMG_IMAGE_STATE_REPAIRABLE = 2,
    IMG_IMAGE_STATE_UNREPAIRABLE = 3
} img_image_state;

typedef struct img_open_result {
    uint32_t struct_size;
    img_image_state image_state;
} img_open_result;

struct img_plugin_desc;

typedef img_status (*img_plugin_open_fn)(
    const img_open_request* request,
    img_io* out_io,
    img_open_result* out_result);

/*
 * Plugin description returned by the exported entry.  abi_version and
 * struct_size are checked by the loader before any other field is read.
 * extensions are lowercase UTF-8 strings that start with '.' and contain no
 * path separator; they stay valid for the lifetime of the loaded module.
 */
typedef struct img_plugin_desc {
    uint32_t abi_version;
    uint32_t struct_size;
    const char* const* extensions;
    uint32_t extension_count;
    uint32_t reserved;
    img_plugin_open_fn open;
} img_plugin_desc;

typedef const img_plugin_desc* (*img_plugin_entry_fn)(void);

#if defined(_WIN32)
    #define IMG_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__)
    #define IMG_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
    #define IMG_PLUGIN_EXPORT
#endif

#ifdef __cplusplus
    #define IMG_PLUGIN_ENTRY extern "C" IMG_PLUGIN_EXPORT
#else
    #define IMG_PLUGIN_ENTRY IMG_PLUGIN_EXPORT
#endif

#ifdef __cplusplus
}
#endif

#endif
