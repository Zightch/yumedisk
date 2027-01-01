#ifndef EXAMPLE_YDEX_H
#define EXAMPLE_YDEX_H
#include <img/img_plugin.h>
#include <stdio.h>

img_status ydex_open(const img_open_request* request, FILE** file, uint64_t* capacity);
int ydex_position(FILE* stream, uint64_t offset);
int ydex_flush(FILE* stream);
#endif
