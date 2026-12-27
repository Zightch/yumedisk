#ifndef YUMEDISK_IO_H
#define YUMEDISK_IO_H

#include <img/img_status.h>

#include <stdint.h>
#include <stdio.h>

img_status io_read(FILE* stream, uint64_t offset, void* buffer, size_t length);
img_status io_write(FILE* stream, uint64_t offset, const void* buffer, size_t length);
img_status io_sync(FILE* stream);
img_status io_size(FILE* stream, uint64_t* size_bytes);
int io_remove(const char* path);

#endif
