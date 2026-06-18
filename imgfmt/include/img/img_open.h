#ifndef IMG_PUBLIC_OPEN_H
#define IMG_PUBLIC_OPEN_H

#include "img_api.h"
#include "img_file.h"
#include "img_format.h"
#include "img_io.h"

#include <stddef.h>
#include <stdint.h>

typedef struct img_file_open_options img_file_open_options;
typedef struct img_file_open_result img_file_open_result;
typedef enum img_open_flags {
    IMG_OPEN_FLAG_NONE = 0,
    IMG_OPEN_FLAG_CREATE_IF_EMPTY = 1u << 0,
    IMG_OPEN_FLAG_SAFE_REPAIR = 1u << 1
} img_open_flags;

struct img_file_open_options {
    img_format_kind format;
    uint32_t open_flags;
    uint64_t create_disk_size_bytes;
    const void* format_options;
    size_t format_options_size;
};

struct img_file_open_result {
    img_format_kind resolved_format;
    uint32_t applied_safe_repairs;
};

#ifdef __cplusplus
extern "C" {
#endif

IMG_API img_status img_file_open(
    img_io* host_io,
    const img_file_open_options* options,
    img_file* out_file,
    img_file_open_result* out_result);

#ifdef __cplusplus
}
#endif

#endif
