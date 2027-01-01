#ifndef YUMEDISK_IMG_PLUGIN_BYTEIO_H
#define YUMEDISK_IMG_PLUGIN_BYTEIO_H

#include <img/img_instance.h>
#include "plugin_sync.h"

/* Instantiate once per plugin translation unit. Keep the actual context type
 * and the platform calling convention; no function-pointer casts or wrappers
 * allocated per open. Identity is stable until close. Read mutable format
 * state only after acquiring the instance lock. */
#define IMG_DEFINE_BYTEIO(type, identity, ready, read_fn, write_fn, fill_fn, flush_fn) \
static type* img_io_acquire(byteio* io) \
{ \
    type* ctx = (type*)io->context; \
    if ((ctx == NULL) || !(identity)) return NULL; \
    img_plugin_lock_acquire(&ctx->lock); \
    if (ready) return ctx; \
    img_plugin_lock_release(&ctx->lock); \
    return NULL; \
} \
static byteio_status img_io_release(type* ctx, byteio_status result) \
{ \
    img_plugin_lock_release(&ctx->lock); \
    return result; \
} \
static byteio_status BYTEIO_CALL img_read(byteio* io, uint64_t off, void* buf, uint64_t len) \
{ \
    type* ctx; \
    byteio_status status = byteio_check_range(io, off, len); \
    if ((status != BYTEIO_STATUS_OK) || (len == 0U)) return status; \
    if (buf == NULL) return BYTEIO_STATUS_INVALID_ARGUMENT; \
    ctx = img_io_acquire(io); \
    if (ctx == NULL) return BYTEIO_STATUS_INVALID_STATE; \
    return img_io_release(ctx, read_fn(ctx, off, buf, len)); \
} \
static byteio_status BYTEIO_CALL img_write(byteio* io, uint64_t off, const void* buf, uint64_t len) \
{ \
    type* ctx; \
    byteio_status status = byteio_check_range(io, off, len); \
    if ((status != BYTEIO_STATUS_OK) || (len == 0U)) return status; \
    if (buf == NULL) return BYTEIO_STATUS_INVALID_ARGUMENT; \
    ctx = img_io_acquire(io); \
    if (ctx == NULL) return BYTEIO_STATUS_INVALID_STATE; \
    return img_io_release(ctx, write_fn(ctx, off, buf, len)); \
} \
static byteio_status BYTEIO_CALL img_fill(byteio* io, uint64_t off, uint64_t len, uint8_t value) \
{ \
    type* ctx; \
    byteio_status status = byteio_check_range(io, off, len); \
    if ((status != BYTEIO_STATUS_OK) || (len == 0U)) return status; \
    ctx = img_io_acquire(io); \
    if (ctx == NULL) return BYTEIO_STATUS_INVALID_STATE; \
    return img_io_release(ctx, fill_fn(ctx, off, len, value)); \
} \
static byteio_status BYTEIO_CALL img_flush(byteio* io) \
{ \
    type* ctx; \
    if (!byteio_is_valid(io)) return BYTEIO_STATUS_INVALID_ARGUMENT; \
    ctx = img_io_acquire(io); \
    if (ctx == NULL) return BYTEIO_STATUS_INVALID_STATE; \
    return img_io_release(ctx, flush_fn(ctx)); \
} \
static void img_bind_byteio(img_instance* instance, type* ctx, uint64_t size) \
{ \
    byteio* io = &instance->io; \
    instance->context = ctx; \
    io->abi_version = BYTEIO_ABI_VERSION; \
    io->struct_size = (uint32_t)sizeof(*io); \
    io->context = ctx; \
    io->size_bytes = size; \
    io->read_at = img_read; \
    io->write_at = img_write; \
    io->fill_range = img_fill; \
    io->flush = img_flush; \
}

#endif
