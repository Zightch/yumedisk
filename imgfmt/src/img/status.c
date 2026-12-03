#include <img/img_status.h>

const char* img_status_string(img_status status)
{
    switch (status) {
    case IMG_STATUS_OK:
        return "ok";
    case IMG_STATUS_USAGE:
        return "usage";
    case IMG_STATUS_INVALID_ARGUMENT:
        return "invalid-argument";
    case IMG_STATUS_NOT_FOUND:
        return "not-found";
    case IMG_STATUS_ALREADY_EXISTS:
        return "already-exists";
    case IMG_STATUS_IO_ERROR:
        return "io-error";
    case IMG_STATUS_UNSUPPORTED:
        return "unsupported";
    case IMG_STATUS_LAYOUT_ERROR:
        return "layout-error";
    case IMG_STATUS_NO_MEMORY:
        return "no-memory";
    case IMG_STATUS_NOT_IMPLEMENTED:
        return "not-implemented";
    case IMG_STATUS_ABORTED:
        return "aborted";
    default:
        return "unknown";
    }
}
