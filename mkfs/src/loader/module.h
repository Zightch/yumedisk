#ifndef YUMEDISK_MKFS_LOADER_MODULE_H
#define YUMEDISK_MKFS_LOADER_MODULE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <img/img_status.h>

#include <stddef.h>

typedef struct mkfs_module_handle mkfs_module_handle;

img_status mkfs_module_get_executable_dir(char** out_dir);
char* mkfs_module_join_path(const char* dir, const char* name);
int mkfs_module_path_is_file(const char* path);
img_status mkfs_module_list_directory(
    const char* dir,
    char*** out_names,
    size_t* out_count,
    char* error,
    size_t error_size);
void mkfs_module_free_directory(char** names, size_t count);
void mkfs_module_free_string(char* text);

img_status mkfs_module_load(
    const char* absolute_path,
    mkfs_module_handle** out_module,
    char* error,
    size_t error_size);
typedef void (*mkfs_module_symbol_fn)(void);

mkfs_module_symbol_fn mkfs_module_lookup_symbol(
    mkfs_module_handle* module,
    const char* symbol_name);
void mkfs_module_unload(mkfs_module_handle* module);

#ifdef __cplusplus
}
#endif

#endif
