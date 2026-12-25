#ifndef VDI_OPEN_H
#define VDI_OPEN_H

#include "internal.h"

img_status vdi_open_with_options(
    const char* path,
    uint32_t open_flags,
    const vdi_file_options* options,
    img_io* out_io);

#endif
