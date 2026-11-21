#ifndef IMGFMT_VDI_PROBE_H
#define IMGFMT_VDI_PROBE_H

#include <img/img_io.h>

#include <stdint.h>

#define IMGFMT_VDI_PRE_HEADER_SIZE 72U
#define IMGFMT_VDI_PRE_HEADER_SIGNATURE_OFFSET 64U
#define IMGFMT_VDI_PRE_HEADER_VERSION_OFFSET 68U
#define IMGFMT_VDI_SIGNATURE UINT32_C(0xBEDA107F)
#define IMGFMT_VDI_FILE_INFO "<<< Oracle VirtualBox Disk Image >>>\n"

img_status imgfmt_vdi_probe(img_io* host_io, int* is_vdi);

#endif
