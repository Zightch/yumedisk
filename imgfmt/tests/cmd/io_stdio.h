#ifndef IMGFMT_TESTCMD_IO_STDIO_H
#define IMGFMT_TESTCMD_IO_STDIO_H

#include <imgfmt/img_io.h>

img_status imgfmt_test_stdio_open(const char* path, img_io* io);
img_status imgfmt_test_stdio_open_or_create_empty(const char* path, img_io* io);

#endif
