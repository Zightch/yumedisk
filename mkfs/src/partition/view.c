#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct mkfs_partition_view_context {
    byteio* backend_io;
    uint64_t base_offset;
    uint64_t size_bytes;
} mkfs_partition_view_context;

/* Validate against the private extent even if a caller passes a modified
 * descriptor copy. The parent ByteIO handles null data and zero-length I/O. */
static byteio_status map_range(
    const byteio* view, uint64_t offset, uint64_t length,
    byteio** disk, uint64_t* absolute)
{
    const mkfs_partition_view_context* context = view ? view->context : NULL;
    if (context == NULL || context->backend_io == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if (offset > context->size_bytes || length > context->size_bytes - offset ||
        offset > UINT64_MAX - context->base_offset) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    *disk = context->backend_io;
    *absolute = context->base_offset + offset;
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL partition_bridge_read(
    byteio* b, uint64_t offset, void* data, uint64_t length)
{
    byteio* disk;
    uint64_t absolute;
    byteio_status status = map_range(b, offset, length, &disk, &absolute);
    return status == BYTEIO_STATUS_OK ? byteio_read_at(disk, absolute, data, length) : status;
}

static byteio_status BYTEIO_CALL partition_bridge_write(
    byteio* b, uint64_t offset, const void* data, uint64_t length)
{
    byteio* disk;
    uint64_t absolute;
    byteio_status status = map_range(b, offset, length, &disk, &absolute);
    return status == BYTEIO_STATUS_OK ? byteio_write_at(disk, absolute, data, length) : status;
}

static byteio_status BYTEIO_CALL partition_bridge_fill(
    byteio* b, uint64_t offset, uint64_t length, uint8_t value)
{
    byteio* disk;
    uint64_t absolute;
    byteio_status status = map_range(b, offset, length, &disk, &absolute);
    return status == BYTEIO_STATUS_OK ? byteio_fill_range(disk, absolute, length, value) : status;
}

static byteio_status BYTEIO_CALL partition_bridge_flush(byteio* b)
{
    mkfs_partition_view_context* context = (b != NULL) ? (mkfs_partition_view_context*)b->context : NULL;

    if ((context == NULL) || (context->backend_io == NULL)) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    return byteio_flush(context->backend_io);
}

static mkfs_status open_partition(
    byteio* disk_io,
    const mkfs_partition_layout* source,
    const mkfs_partition_plan_handle* plan,
    mkfs_partition_io* out_partition)
{
    mkfs_partition_view_context* context;
    mkfs_partition_layout layout;
    mkfs_status status;

    if (out_partition == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    memset(out_partition, 0, sizeof(*out_partition));
    status = mkfs_partition_resolve(disk_io, source, plan, &layout);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    context = (mkfs_partition_view_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }
    context->backend_io = disk_io;
    context->base_offset = layout.partition_offset_bytes;
    context->size_bytes = layout.partition_size_bytes;

    out_partition->io.abi_version = BYTEIO_ABI_VERSION;
    out_partition->io.struct_size = (uint32_t)sizeof(out_partition->io);
    out_partition->io.context = context;
    out_partition->io.size_bytes = layout.partition_size_bytes;
    out_partition->io.read_at = partition_bridge_read;
    out_partition->io.write_at = partition_bridge_write;
    out_partition->io.fill_range = partition_bridge_fill;
    out_partition->io.flush = partition_bridge_flush;
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_partition_open(
    byteio* disk_io,
    const mkfs_partition_layout* layout,
    mkfs_partition_io* out_partition)
{
    return open_partition(disk_io, layout, NULL, out_partition);
}

mkfs_status mkfs_partition_open_planned(
    byteio* disk_io,
    const mkfs_partition_plan_handle* plan,
    mkfs_partition_io* out_partition)
{
    return open_partition(disk_io, NULL, plan, out_partition);
}

void mkfs_partition_close(mkfs_partition_io* partition)
{
    if (partition == NULL) {
        return;
    }
    if (partition->io.context != NULL) {
        memset(partition->io.context, 0, sizeof(mkfs_partition_view_context));
        free(partition->io.context);
    }
    memset(partition, 0, sizeof(*partition));
}
