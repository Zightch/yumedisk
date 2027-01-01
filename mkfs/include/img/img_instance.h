#ifndef YUMEDISK_IMG_INSTANCE_H
#define YUMEDISK_IMG_INSTANCE_H

#include "img_status.h"
#include "byteio.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct img_instance img_instance;

typedef enum img_image_state {
    IMG_IMAGE_STATE_UNKNOWN = 0,
    IMG_IMAGE_STATE_CLEAN = 1,
    IMG_IMAGE_STATE_REPAIRABLE = 2,
    IMG_IMAGE_STATE_UNREPAIRABLE = 3
} img_image_state;

/*
 * Image instance handle (ABI 2). Image management (open/create, image_state,
 * SAFE_REPAIR, resize, close) stays on img_instance; byte access is the
 * embedded standard byteio descriptor. io.size_bytes is the only public
 * capacity source. Management context and io.context are independent
 * provider-owned pointers. The embedded descriptor is valid until resize,
 * close or provider/module release; stop all access before resize/close, and
 * do not use old ByteIO copies across resize/close.
 */
struct img_instance {
    void* context;
    byteio io;
    img_status (*resize)(img_instance* instance, uint64_t size_bytes);
    img_status (*image_state)(img_instance* instance, img_image_state* out_state);
    void (*close)(img_instance* instance);
};

static inline int img_instance_is_complete(const img_instance* instance)
{
    return (instance != NULL) &&
           (instance->resize != NULL) &&
           (instance->image_state != NULL) &&
           (instance->close != NULL) &&
           byteio_is_valid(&instance->io);
}

static inline img_status img_instance_resize(
    img_instance* instance,
    uint64_t size_bytes)
{
    img_status status;

    if ((instance == NULL) || (instance->resize == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = instance->resize(instance, size_bytes);
    if (status == IMG_STATUS_OK) {
        instance->io.size_bytes = size_bytes;
    }
    return status;
}

static inline img_status img_instance_image_state(
    img_instance* instance,
    img_image_state* out_state)
{
    if (out_state != NULL) {
        *out_state = IMG_IMAGE_STATE_UNKNOWN;
    }
    if ((instance == NULL) || (instance->image_state == NULL) || (out_state == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return instance->image_state(instance, out_state);
}

static inline void img_instance_close(img_instance* instance)
{
    if (instance == NULL) {
        return;
    }
    if (instance->close != NULL) {
        instance->close(instance);
        return;
    }
    memset(instance, 0, sizeof(*instance));
}

#ifdef __cplusplus
}
#endif

#endif
