#include "imgfmt_vdi_probe.h"

#include <string.h>

static uint32_t imgfmt_vdi_probe_read_le32(const unsigned char* data)
{
    return ((uint32_t)data[0]) |
           ((uint32_t)data[1] << 8U) |
           ((uint32_t)data[2] << 16U) |
           ((uint32_t)data[3] << 24U);
}

img_status imgfmt_vdi_probe(img_io* host_io, int* is_vdi)
{
    unsigned char pre_header[IMGFMT_VDI_PRE_HEADER_SIZE];
    img_status status;

    if ((host_io == NULL) || (is_vdi == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    *is_vdi = 0;
    if (host_io->size_bytes < IMGFMT_VDI_PRE_HEADER_SIZE) {
        return IMG_STATUS_OK;
    }

    status = img_io_read_at(host_io, 0U, pre_header, sizeof(pre_header));
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if ((memcmp(pre_header, IMGFMT_VDI_FILE_INFO, sizeof(IMGFMT_VDI_FILE_INFO) - 1U) == 0) &&
        (imgfmt_vdi_probe_read_le32(pre_header + IMGFMT_VDI_PRE_HEADER_SIGNATURE_OFFSET) == IMGFMT_VDI_SIGNATURE)) {
        *is_vdi = 1;
    }
    return IMG_STATUS_OK;
}
