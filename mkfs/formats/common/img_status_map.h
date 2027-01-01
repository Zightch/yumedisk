#ifndef YUMEDISK_FORMATS_IMG_STATUS_MAP_H
#define YUMEDISK_FORMATS_IMG_STATUS_MAP_H

#include <img/img_status.h>
#include <byteio.h>

/* Explicit conversion from plugin-internal img_status to ByteIO status at the
 * embedded ByteIO callback boundary. Callers check operation-specific states
 * that ByteIO represents precisely (for example READ_ONLY and OUT_OF_RANGE)
 * before using this fallback mapping. */
static inline byteio_status img_status_to_byteio_status(img_status status)
{
    switch (status) {
    case IMG_STATUS_OK:
        return BYTEIO_STATUS_OK;
    case IMG_STATUS_INVALID_ARGUMENT:
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    case IMG_STATUS_UNSUPPORTED:
    case IMG_STATUS_NOT_IMPLEMENTED:
        return BYTEIO_STATUS_UNSUPPORTED;
    case IMG_STATUS_ABORTED:
        return BYTEIO_STATUS_INVALID_STATE;
    default:
        return BYTEIO_STATUS_IO_ERROR;
    }
}

#endif
