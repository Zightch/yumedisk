#ifndef MKFS_LOADER_PRIVATE_H
#define MKFS_LOADER_PRIVATE_H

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

void loader_set_error(char* error, size_t error_size, const char* text);
int loader_match_plugin_filename(
    const char* filename,
    char* name_out,
    size_t name_size);
img_status loader_load_plugin(
    const char* plugin_path,
    const char* plugin_name,
    mkfs_plugin_module* out_plugin,
    char* error,
    size_t error_size);
void loader_free_plugin(mkfs_plugin_module* plugin);
img_status loader_open_with_plugin(
    mkfs_plugin_module* plugin,
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    img_instance* out_io,
    img_open_result* out_result,
    char* error,
    size_t error_size);

#endif
