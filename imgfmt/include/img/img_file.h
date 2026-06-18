#ifndef IMG_PUBLIC_FILE_H
#define IMG_PUBLIC_FILE_H

#include "img_api.h"
#include "img_status.h"

#include <stddef.h>
#include <stdint.h>

typedef struct img_file img_file;

struct img_file {
    void* context;
    uint64_t size_bytes;
    img_status (*read_at)(img_file* file, uint64_t offset, void* data, size_t length);
    img_status (*write_at)(img_file* file, uint64_t offset, const void* data, size_t length);
    img_status (*fill_range)(img_file* file, uint64_t offset, uint64_t length, uint8_t value);
    img_status (*flush)(img_file* file);
    void (*close)(img_file* file);
};

#ifdef __cplusplus
extern "C" {
#endif

IMG_API img_status img_file_read_at(img_file* file, uint64_t offset, void* data, size_t length);
IMG_API img_status img_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length);
IMG_API img_status img_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value);
IMG_API img_status img_file_flush(img_file* file);
IMG_API void img_file_close(img_file* file);

#ifdef __cplusplus
}
#endif

#endif
