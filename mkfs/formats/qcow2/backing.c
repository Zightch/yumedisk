#include "backing.h"

#include <string.h>

img_status backing_format_parse(
    const uint8_t* data,
    uint32_t length,
    backing_format_kind* out_format)
{
    uint32_t index;

    if ((data == NULL) || (out_format == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    for (index = 0U; index < length; ++index) {
        if (data[index] == 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if ((length == 3U) && (memcmp(data, "raw", 3U) == 0)) {
        *out_format = BACKING_FORMAT_RAW;
        return IMG_STATUS_OK;
    }
    if ((length == 5U) && (memcmp(data, "qcow2", 5U) == 0)) {
        *out_format = BACKING_FORMAT_QCOW2;
        return IMG_STATUS_OK;
    }
    *out_format = BACKING_FORMAT_NONE;
    return IMG_STATUS_UNSUPPORTED;
}

const char* backing_format_name(backing_format_kind format)
{
    switch (format) {
    case BACKING_FORMAT_RAW:
        return "raw";
    case BACKING_FORMAT_QCOW2:
        return "qcow2";
    default:
        return "";
    }
}
