#ifndef IMG_PUBLIC_STATUS_H
#define IMG_PUBLIC_STATUS_H

#include "img_api.h"

typedef enum img_status {
    IMG_STATUS_OK = 0,
    IMG_STATUS_USAGE = 1,
    IMG_STATUS_INVALID_ARGUMENT = 2,
    IMG_STATUS_NOT_FOUND = 3,
    IMG_STATUS_ALREADY_EXISTS = 4,
    IMG_STATUS_IO_ERROR = 5,
    IMG_STATUS_UNSUPPORTED = 6,
    IMG_STATUS_LAYOUT_ERROR = 7,
    IMG_STATUS_NO_MEMORY = 8,
    IMG_STATUS_NOT_IMPLEMENTED = 9,
    IMG_STATUS_ABORTED = 10
} img_status;

#ifdef __cplusplus
extern "C" {
#endif

IMG_API const char* img_status_string(img_status status);

#ifdef __cplusplus
}
#endif

#endif
