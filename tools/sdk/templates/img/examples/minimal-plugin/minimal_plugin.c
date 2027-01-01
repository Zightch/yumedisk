/* The instance owns the stream. Its ByteIO only borrows it. */
#include "ydex.h"
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define flockfile _lock_file
#define funlockfile _unlock_file
#endif

typedef struct {
    FILE* file;
    int read_only;
} image;

/* A seek and the entire transfer must be serialized together, including all
 * chunks of a fill. The caller has already stopped I/O before close. */
static byteio_status transfer(byteio* io, uint64_t offset, uint64_t length,
                              void* dst, const void* src, int fill)
{
    byteio_status status = byteio_check_range(io, offset, length);
    if (status != BYTEIO_STATUS_OK || !length) return status;
    if (!dst && !src && fill < 0) return BYTEIO_STATUS_INVALID_ARGUMENT;
    image* ctx = io->context;
    if (!dst && ctx->read_only) return BYTEIO_STATUS_READ_ONLY;

    FILE* file = ctx->file;
    flockfile(file);
    int ok = ydex_position(file, offset);
    if (ok && dst) {
        ok = fread(dst, 1, (size_t)length, file) == length;
    } else if (ok && src) {
        ok = fwrite(src, 1, (size_t)length, file) == length;
    } else if (ok) {
        unsigned char block[16384];
        memset(block, fill, sizeof(block));
        while (ok && length) {
            size_t n = length < sizeof(block) ? (size_t)length : sizeof(block);
            ok = fwrite(block, 1, n, file) == n;
            length -= n;
        }
    }
    funlockfile(file);
    return ok ? BYTEIO_STATUS_OK : BYTEIO_STATUS_IO_ERROR;
}

static byteio_status BYTEIO_CALL read_at(byteio* io, uint64_t o, void* dst, uint64_t n)
{ return transfer(io, o, n, dst, NULL, -1); }
static byteio_status BYTEIO_CALL write_at(byteio* io, uint64_t o, const void* src, uint64_t n)
{ return transfer(io, o, n, NULL, src, -1); }
static byteio_status BYTEIO_CALL fill_range(byteio* io, uint64_t o, uint64_t n, uint8_t value)
{ return transfer(io, o, n, NULL, NULL, value); }

static byteio_status BYTEIO_CALL flush(byteio* io)
{
    image* ctx = io->context;
    if (ctx->read_only) return BYTEIO_STATUS_OK;
    flockfile(ctx->file);
    int ok = ydex_flush(ctx->file);
    funlockfile(ctx->file);
    return ok ? BYTEIO_STATUS_OK : BYTEIO_STATUS_IO_ERROR;
}

static img_status resize(img_instance* instance, uint64_t size)
{
    (void)instance;
    (void)size;
    return IMG_STATUS_UNSUPPORTED;
}

static img_status state(img_instance* instance, img_image_state* result)
{
    (void)instance;
    *result = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

static void close_image(img_instance* instance)
{
    image* ctx = instance->context;
    fclose(ctx->file);
    free(ctx);
}

static img_status open_image(const img_open_request* req, img_instance* out, img_open_result* result)
{
    if (!result || result->struct_size != sizeof(*result)) return IMG_STATUS_INVALID_ARGUMENT;
    result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if (!out) return IMG_STATUS_INVALID_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (!req || !req->path || !*req->path || req->reserved || req->reserved_size)
        return IMG_STATUS_INVALID_ARGUMENT;

    uint32_t flags = req->open_flags;
    uint32_t modes = IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_ALLOW_CREATE | IMG_OPEN_FLAG_MUST_CREATE;
    uint32_t mode = flags & modes;
    int read_only = (flags & IMG_OPEN_FLAG_READ_ONLY) != 0;
    if ((flags & ~(modes | IMG_OPEN_FLAG_READ_ONLY | IMG_OPEN_FLAG_SAFE_REPAIR)) ||
        (mode & (mode - 1)) || (mode == IMG_OPEN_FLAG_MUST_CREATE && read_only))
        return IMG_STATUS_INVALID_ARGUMENT;
    if ((mode == IMG_OPEN_FLAG_MUST_CREATE && (flags & IMG_OPEN_FLAG_SAFE_REPAIR)) ||
        (req->sector_size && req->sector_size != 512)) return IMG_STATUS_UNSUPPORTED;

    image* ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return IMG_STATUS_NO_MEMORY;
    uint64_t capacity;
    img_status status = ydex_open(req, &ctx->file, &capacity);
    if (status != IMG_STATUS_OK) {
        if (status == IMG_STATUS_LAYOUT_ERROR) result->image_state = IMG_IMAGE_STATE_UNREPAIRABLE;
        free(ctx);
        return status;
    }
    ctx->read_only = read_only;
    out->context = ctx;
    out->io = (byteio){BYTEIO_ABI_VERSION, sizeof(byteio), ctx, capacity,
                       read_at, write_at, fill_range, flush};
    out->resize = resize;
    out->image_state = state;
    out->close = close_image;
    result->image_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    static const char* const extensions[] = {".ydex"};
    static const img_plugin_desc plugin = {
        IMG_PLUGIN_ABI_VERSION, sizeof(img_plugin_desc), extensions, 1, 0, open_image
    };
    return &plugin;
}
