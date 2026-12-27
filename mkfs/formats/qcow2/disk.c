#include "api.h"
#include "disk.h"

#include "backing.h"
#include "file_ops.h"
#include "endian.h"
#include "io.h"
#include "mapping.h"
#include "path_policy.h"
#include "refcount.h"
#include "validate.h"

#include <stdlib.h>
#include <string.h>

#define EXT_END_TYPE 0x00000000u
#define EXT_BACKING_FORMAT_TYPE 0xe2792acau

typedef struct prepare_context {
    uint64_t create_size_bytes;
    uint32_t cluster_bits;
    cluster_geometry geometry;
    layout_plan plan;
    int plan_ready;
    int has_backing;
    backing_format_kind backing_format;
    char backing_name[PATH_POLICY_NAME_MAX + 1U];
    uint32_t backing_name_length;
    const char* backing_path;
    backing_source pending_backing;
} prepare_context;

static void disk_reset(image_disk* disk);
static img_status disk_ensure_refcount_block(image_disk* disk, uint64_t block_index);
static img_status disk_alloc_cluster(image_disk* disk, uint64_t* out_offset);
static img_status disk_release_cluster(image_disk* disk, uint64_t host_offset);
static img_status disk_cow_l2_table(
    image_disk* disk,
    uint64_t l1_index,
    uint64_t old_l2_offset,
    uint64_t* new_l2_offset_out);

static int cluster_size_to_bits(uint32_t cluster_size, uint32_t* out_bits)
{
    uint32_t bits = 0U;

    if ((cluster_size < MIN_CLUSTER_SIZE) ||
        (cluster_size > MAX_CLUSTER_SIZE) ||
        ((cluster_size & (cluster_size - 1U)) != 0U)) {
        return 0;
    }
    while ((1u << bits) < cluster_size) {
        bits += 1U;
    }
    *out_bits = bits;
    return 1;
}

static img_status prepare_create(void* user)
{
    prepare_context* context = (prepare_context*)user;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((context->create_size_bytes == 0U) ||
        ((context->create_size_bytes % 512U) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!plan_blank_layout(
            &context->geometry,
            context->create_size_bytes,
            &context->plan)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context->plan_ready = 1;
    return IMG_STATUS_OK;
}

static void backing_source_reset(backing_source* source)
{
    if (source == NULL) {
        return;
    }
    if (source->qcow2 != NULL) {
        disk_reset(source->qcow2);
        free(source->qcow2);
        source->qcow2 = NULL;
    }
    if (source->raw_stream != NULL) {
        (void)fclose(source->raw_stream);
        source->raw_stream = NULL;
    }
    memset(source, 0, sizeof(*source));
}

static void disk_reset(image_disk* disk)
{
    if (disk == NULL) {
        return;
    }
    backing_source_reset(&disk->backing);
    free(disk->refcount_table);
    free(disk->cluster_buf);
    free(disk->refcount_buf);
    if (disk->stream != NULL) {
        (void)fclose(disk->stream);
    }
    memset(disk, 0, sizeof(*disk));
}

static img_status disk_allocate_buffers(image_disk* disk)
{
    size_t cluster_size = (size_t)disk->geometry.cluster_size;

    disk->cluster_buf = (uint8_t*)malloc(cluster_size);
    disk->refcount_buf = (uint8_t*)malloc(cluster_size);
    if ((disk->cluster_buf == NULL) || (disk->refcount_buf == NULL)) {
        return IMG_STATUS_NO_MEMORY;
    }
    return IMG_STATUS_OK;
}

static img_status disk_read_u64(image_disk* disk, uint64_t offset, uint64_t* value)
{
    uint8_t bytes[8];
    img_status status;

    status = io_read(disk->stream, offset, bytes, sizeof(bytes));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *value = read_be64(bytes);
    return IMG_STATUS_OK;
}

static img_status disk_write_u64(image_disk* disk, uint64_t offset, uint64_t value)
{
    uint8_t bytes[8];

    write_be64(bytes, value);
    return io_write(disk->stream, offset, bytes, sizeof(bytes));
}

/* Write the contiguous header fields [24, 64) in one operation so resizes
 * publish virtual size, L1 location/size and refcount table together. */
static img_status disk_commit_header(
    image_disk* disk,
    uint64_t virtual_size,
    uint32_t l1_size,
    uint64_t l1_table_offset,
    uint64_t refcount_table_offset,
    uint32_t refcount_table_clusters)
{
    image_header next = disk->header;
    uint8_t bytes[HEADER_V3_SIZE];
    img_status status;

    next.virtual_size = virtual_size;
    next.l1_size = l1_size;
    next.l1_table_offset = l1_table_offset;
    next.refcount_table_offset = refcount_table_offset;
    next.refcount_table_clusters = refcount_table_clusters;
    header_encode(&next, bytes);
    status = io_write(disk->stream, 24U, bytes + 24U, 40U);
    if (status == IMG_STATUS_OK) {
        disk->header = next;
    }
    return status;
}

static int disk_state_supported(const image_disk* disk)
{
    const image_header* header = &disk->header;

    return (header->crypt_method == 0U) &&
           (header->nb_snapshots == 0U) &&
           (header->snapshots_offset == 0U) &&
           (header->incompatible_features == 0U) &&
           (header->compatible_features == 0U) &&
           (header->autoclear_features == 0U) &&
           (header->refcount_order == REFCOUNT_ORDER_PHASE1) &&
           (header->compression_type == 0U);
}

static int disk_bytes_all_zero(const uint8_t* data, size_t length)
{
    size_t index;

    for (index = 0U; index < length; ++index) {
        if (data[index] != 0U) {
            return 0;
        }
    }
    return 1;
}

static img_status disk_read_l1(
    image_disk* disk,
    uint64_t l1_index,
    int* has_l2,
    uint64_t* l2_offset,
    int* copied)
{
    uint64_t raw;
    img_status status;

    if (l1_index >= (uint64_t)disk->header.l1_size) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = disk_read_u64(
        disk,
        disk->header.l1_table_offset + (l1_index * 8U),
        &raw);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return l1_decode(raw, has_l2, l2_offset, copied);
}

static img_status disk_write_l1(
    image_disk* disk,
    uint64_t l1_index,
    uint64_t l2_offset,
    int copied)
{
    if (l1_index >= (uint64_t)disk->header.l1_size) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return disk_write_u64(
        disk,
        disk->header.l1_table_offset + (l1_index * 8U),
        l1_encode(l2_offset, copied));
}

static img_status disk_read_l2(
    image_disk* disk,
    uint64_t l2_table_offset,
    uint64_t l2_index,
    uint64_t* raw)
{
    if (l2_index >= disk->geometry.l2_entries) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return disk_read_u64(disk, l2_table_offset + (l2_index * 8U), raw);
}

static img_status disk_write_l2(
    image_disk* disk,
    uint64_t l2_table_offset,
    uint64_t l2_index,
    uint64_t raw)
{
    if (l2_index >= disk->geometry.l2_entries) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return disk_write_u64(disk, l2_table_offset + (l2_index * 8U), raw);
}

static int overlay_header_layout(
    const cluster_geometry* geometry,
    backing_format_kind format,
    uint32_t name_length,
    uint64_t* out_backing_offset)
{
    const char* format_name = backing_format_name(format);
    uint64_t format_length;
    uint64_t padded_format;
    uint64_t cursor = HEADER_V3_SIZE;
    uint64_t backing_offset;

    if ((geometry == NULL) || (out_backing_offset == NULL)) {
        return 0;
    }
    if ((format == BACKING_FORMAT_NONE) ||
        (name_length == 0U) || (name_length > BACKING_NAME_MAX)) {
        return 0;
    }
    format_length = (uint64_t)strlen(format_name);
    if (!align_up_u64(format_length, 8U, &padded_format)) {
        return 0;
    }
    if (!checked_add_u64(cursor, 8U, &cursor) ||
        !checked_add_u64(cursor, padded_format, &cursor) ||
        !checked_add_u64(cursor, 8U, &cursor)) {
        return 0;
    }
    backing_offset = cursor;
    if ((backing_offset >= geometry->cluster_size) ||
        !checked_add_u64(backing_offset, (uint64_t)name_length, &cursor) ||
        (cursor > geometry->cluster_size)) {
        return 0;
    }
    *out_backing_offset = backing_offset;
    return 1;
}

static img_status disk_read_bounded(
    image_disk* disk,
    uint64_t offset,
    uint8_t* out,
    size_t length);

static img_status disk_read_backing_piece(
    image_disk* disk,
    uint64_t offset,
    uint8_t* out,
    size_t length)
{
    switch (disk->backing.format) {
    case BACKING_FORMAT_NONE:
        memset(out, 0, length);
        return IMG_STATUS_OK;
    case BACKING_FORMAT_RAW:
        memset(out, 0, length);
        if (offset < disk->backing.raw_size) {
            uint64_t available = disk->backing.raw_size - offset;
            size_t take = (available < (uint64_t)length) ? (size_t)available : length;

            if (take != 0U) {
                return io_read(disk->backing.raw_stream, offset, out, take);
            }
        }
        return IMG_STATUS_OK;
    case BACKING_FORMAT_QCOW2:
        if (disk->backing.qcow2 == NULL) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        return disk_read_bounded(disk->backing.qcow2, offset, out, length);
    default:
        return IMG_STATUS_LAYOUT_ERROR;
    }
}

static img_status disk_read_layer(
    image_disk* disk,
    uint64_t offset,
    uint8_t* out,
    size_t length)
{
    uint64_t cluster_size;
    img_status status;

    cluster_size = disk->geometry.cluster_size;
    while (length != 0U) {
        uint64_t cluster_index = offset / cluster_size;
        uint64_t in_cluster = offset % cluster_size;
        uint64_t remaining = cluster_size - in_cluster;
        size_t piece = (remaining < (uint64_t)length) ? (size_t)remaining : length;
        uint64_t l1_index = cluster_index / disk->geometry.l2_entries;
        uint64_t l2_index = cluster_index % disk->geometry.l2_entries;
        int has_l2 = 0;
        uint64_t l2_offset = 0U;
        uint64_t l2_raw = 0U;
        l2_entry descriptor;

        status = disk_read_l1(disk, l1_index, &has_l2, &l2_offset, NULL);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (has_l2 == 0) {
            status = disk_read_backing_piece(disk, offset, out, piece);
        } else {
            status = disk_read_l2(disk, l2_offset, l2_index, &l2_raw);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            status = l2_decode(l2_raw, &descriptor);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            if (descriptor.kind == L2_COMPRESSED) {
                return IMG_STATUS_UNSUPPORTED;
            }
            if (descriptor.kind == L2_ZERO) {
                memset(out, 0, piece);
                status = IMG_STATUS_OK;
            } else if (descriptor.kind == L2_UNALLOCATED) {
                status = disk_read_backing_piece(disk, offset, out, piece);
            } else if (descriptor.kind == L2_NORMAL) {
                status = io_read(
                    disk->stream,
                    descriptor.host_offset + in_cluster,
                    out,
                    piece);
            } else {
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
        if (status != IMG_STATUS_OK) {
            return status;
        }
        offset += (uint64_t)piece;
        out += piece;
        length -= piece;
    }
    return IMG_STATUS_OK;
}

static img_status disk_read_bounded(
    image_disk* disk,
    uint64_t offset,
    uint8_t* out,
    size_t length)
{
    size_t inside = 0U;

    if (disk == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (offset < disk->header.virtual_size) {
        uint64_t available = disk->header.virtual_size - offset;
        img_status status;

        inside = (available < (uint64_t)length) ? (size_t)available : length;
        status = disk_read_layer(disk, offset, out, inside);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    if (inside < length) {
        memset(out + inside, 0, length - inside);
    }
    return IMG_STATUS_OK;
}

static img_status disk_create_write(
    prepare_context* context,
    FILE* stream,
    image_disk* disk)
{
    image_header header;
    const cluster_geometry geometry = context->geometry;
    const layout_plan plan = context->plan;
    uint64_t cluster_size = geometry.cluster_size;
    uint64_t entries_per_block = geometry.refcount_block_entries;
    uint64_t entries_per_table = geometry.refcount_table_entries;
    uint64_t table_capacity;
    uint64_t cluster_index;
    uint8_t* buffer = NULL;
    uint64_t* table = NULL;
    img_status status = IMG_STATUS_OK;

    memset(&header, 0, sizeof(header));
    header.cluster_bits = geometry.cluster_bits;
    header.virtual_size = context->create_size_bytes;
    header.crypt_method = 0U;
    header.l1_size = (uint32_t)plan.l1_size;
    header.l1_table_offset = plan.l1_table_offset;
    header.refcount_table_offset = plan.refcount_table_offset;
    if ((plan.refcount_table_clusters > UINT32_MAX) ||
        (plan.l1_size > UINT32_MAX)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    header.refcount_table_clusters = (uint32_t)plan.refcount_table_clusters;
    header.nb_snapshots = 0U;
    header.snapshots_offset = 0U;
    header.incompatible_features = 0U;
    header.compatible_features = 0U;
    header.autoclear_features = 0U;
    header.refcount_order = REFCOUNT_ORDER_PHASE1;
    header.header_length = HEADER_V3_SIZE;
    header.compression_type = 0U;
    if (context->has_backing != 0) {
        uint64_t backing_offset = 0U;

        if (!overlay_header_layout(
                &geometry,
                context->backing_format,
                context->backing_name_length,
                &backing_offset)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        header.backing_file_offset = backing_offset;
        header.backing_file_size = context->backing_name_length;
        header.backing.present = 1;
        header.backing.name_size = context->backing_name_length;
        header.backing.format = context->backing_format;
        memcpy(
            header.backing.name,
            context->backing_name,
            context->backing_name_length);
    }

    if (mkfs_file_truncate(stream, plan.file_size_bytes) != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    buffer = (uint8_t*)malloc((size_t)cluster_size);
    if (buffer == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    /* Refcount blocks. */
    for (cluster_index = 0U; cluster_index < plan.refcount_block_count; ++cluster_index) {
        uint64_t block_start;
        uint64_t count;
        uint64_t entry_index;

        memset(buffer, 0, (size_t)cluster_size);
        if (!checked_mul_u64(cluster_index, entries_per_block, &block_start)) {
            status = IMG_STATUS_INVALID_ARGUMENT;
            goto cleanup;
        }
        if (block_start >= plan.total_clusters) {
            count = 0U;
        } else {
            uint64_t remaining = plan.total_clusters - block_start;

            count = (remaining < entries_per_block) ? remaining : entries_per_block;
        }
        for (entry_index = 0U; entry_index < count; ++entry_index) {
            refcount_block_set(buffer, entry_index, 1U);
        }
        status = io_write(
            stream,
            plan.refcount_blocks_offset + (cluster_index * cluster_size),
            buffer,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }

    /* Refcount table. */
    if (!checked_mul_u64(
            plan.refcount_table_clusters,
            entries_per_table,
            &table_capacity) ||
        (table_capacity > (SIZE_MAX / sizeof(uint64_t)))) {
        status = IMG_STATUS_INVALID_ARGUMENT;
        goto cleanup;
    }
    for (cluster_index = 0U; cluster_index < plan.refcount_table_clusters; ++cluster_index) {
        uint64_t entry_index;

        memset(buffer, 0, (size_t)cluster_size);
        for (entry_index = 0U; entry_index < entries_per_table; ++entry_index) {
            uint64_t table_index = (cluster_index * entries_per_table) + entry_index;

            if (table_index >= plan.refcount_block_count) {
                break;
            }
            write_be64(
                buffer + (entry_index * 8U),
                refcount_table_entry_encode(
                    plan.refcount_blocks_offset + (table_index * cluster_size)));
        }
        status = io_write(
            stream,
            plan.refcount_table_offset + (cluster_index * cluster_size),
            buffer,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }

    /* Header, optional backing extensions/name and explicit END are written
     * last within the first cluster. */
    memset(buffer, 0, (size_t)cluster_size);
    header_encode(&header, buffer);
    if (context->has_backing != 0) {
        const char* format_name = backing_format_name(context->backing_format);
        uint32_t format_length = (uint32_t)strlen(format_name);
        uint64_t cursor = HEADER_V3_SIZE;
        uint64_t aligned = 0U;

        write_be32(buffer + cursor, EXT_BACKING_FORMAT_TYPE);
        cursor += 4U;
        write_be32(buffer + cursor, format_length);
        cursor += 4U;
        memcpy(buffer + cursor, format_name, format_length);
        cursor += format_length;
        if (!align_up_u64(cursor, 8U, &aligned)) {
            status = IMG_STATUS_INVALID_ARGUMENT;
            goto cleanup;
        }
        cursor = aligned;
        write_be32(buffer + cursor, EXT_END_TYPE);
        cursor += 4U;
        write_be32(buffer + cursor, 0U);
        cursor += 4U;
        if (cursor != header.backing_file_offset) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        memcpy(
            buffer + cursor,
            context->backing_name,
            context->backing_name_length);
    }
    status = io_write(stream, 0U, buffer, (size_t)cluster_size);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    status = io_sync(stream);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }

    table = (uint64_t*)calloc((size_t)table_capacity, sizeof(uint64_t));
    if (table == NULL) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }
    for (cluster_index = 0U; cluster_index < plan.refcount_block_count; ++cluster_index) {
        table[cluster_index] = plan.refcount_blocks_offset + (cluster_index * cluster_size);
    }
    memset(disk, 0, sizeof(*disk));
    disk->stream = stream;
    disk->read_only = 0;
    disk->header = header;
    disk->geometry = geometry;
    disk->refcount_table = table;
    disk->refcount_table_capacity = table_capacity;
    disk->refcount_table_clusters = plan.refcount_table_clusters;
    disk->refcount_table_offset = plan.refcount_table_offset;
    disk->scan_block_index = 0U;
    disk->scan_entry_index = 0U;
    free(buffer);
    buffer = NULL;
    status = disk_allocate_buffers(disk);
    if (status != IMG_STATUS_OK) {
        free(disk->refcount_table);
        disk->refcount_table = NULL;
        disk->stream = NULL;
        goto cleanup;
    }
    if (context->pending_backing.format != BACKING_FORMAT_NONE) {
        disk->backing = context->pending_backing;
        memset(&context->pending_backing, 0, sizeof(context->pending_backing));
    }
    table = NULL;

cleanup:
    free(buffer);
    free(table);
    return status;
}

static img_status disk_refcount_get(
    image_disk* disk,
    uint64_t cluster_index,
    uint16_t* value)
{
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t block_index = cluster_index / entries_per_block;
    uint64_t entry_index = cluster_index % entries_per_block;
    img_status status;

    if (block_index >= disk->refcount_table_capacity) {
        *value = 0U;
        return IMG_STATUS_OK;
    }
    if (disk->refcount_table[block_index] == 0U) {
        *value = 0U;
        return IMG_STATUS_OK;
    }
    status = io_read(
        disk->stream,
        disk->refcount_table[block_index],
        disk->refcount_buf,
        (size_t)disk->geometry.cluster_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *value = refcount_block_get(disk->refcount_buf, entry_index);
    return IMG_STATUS_OK;
}

static img_status disk_refcount_set(
    image_disk* disk,
    uint64_t cluster_index,
    uint16_t value)
{
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t block_index = cluster_index / entries_per_block;
    uint64_t entry_index = cluster_index % entries_per_block;
    img_status status;

    if ((block_index >= disk->refcount_table_capacity) ||
        (disk->refcount_table[block_index] == 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = io_read(
        disk->stream,
        disk->refcount_table[block_index],
        disk->refcount_buf,
        (size_t)disk->geometry.cluster_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    refcount_block_set(disk->refcount_buf, entry_index, value);
    return io_write(
        disk->stream,
        disk->refcount_table[block_index],
        disk->refcount_buf,
        (size_t)disk->geometry.cluster_size);
}

static img_status disk_refcount_increment(image_disk* disk, uint64_t cluster_index)
{
    uint16_t value = 0U;
    img_status status;

    status = disk_refcount_get(disk, cluster_index, &value);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (value == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (value == 0xffffU) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return disk_refcount_set(disk, cluster_index, (uint16_t)(value + 1U));
}

static img_status disk_refcount_decrement(image_disk* disk, uint64_t cluster_index)
{
    uint16_t value = 0U;
    img_status status;

    status = disk_refcount_get(disk, cluster_index, &value);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (value == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return disk_refcount_set(disk, cluster_index, (uint16_t)(value - 1U));
}

static img_status disk_ensure_refcount_block(image_disk* disk, uint64_t block_index)
{
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t cluster_index;
    uint64_t block_offset;
    uint64_t end_offset;
    img_status status;

    if ((block_index < disk->refcount_table_capacity) &&
        (disk->refcount_table[block_index] != 0U)) {
        return IMG_STATUS_OK;
    }
    if (block_index >= disk->refcount_table_capacity) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!checked_mul_u64(block_index, entries_per_block, &cluster_index) ||
        !checked_mul_u64(cluster_index, cluster_size, &block_offset) ||
        (block_offset >= HOST_OFFSET_LIMIT) ||
        !checked_add_u64(block_offset, cluster_size, &end_offset) ||
        (end_offset > HOST_OFFSET_LIMIT)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    memset(disk->refcount_buf, 0, (size_t)cluster_size);
    refcount_block_set(disk->refcount_buf, 0U, 1U);
    status = io_write(
        disk->stream,
        block_offset,
        disk->refcount_buf,
        (size_t)cluster_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    disk->refcount_table[block_index] = block_offset;
    status = disk_write_u64(
        disk,
        disk->refcount_table_offset + (block_index * 8U),
        refcount_table_entry_encode(block_offset));
    if (status != IMG_STATUS_OK) {
        disk->refcount_table[block_index] = 0U;
        return status;
    }
    return IMG_STATUS_OK;
}

static img_status disk_grow_refcount_table(image_disk* disk)
{
    uint64_t old_clusters = disk->refcount_table_clusters;
    uint64_t old_capacity = disk->refcount_table_capacity;
    uint64_t old_table_offset = disk->refcount_table_offset;
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t entries_per_table = disk->geometry.refcount_table_entries;
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t new_clusters;
    uint64_t new_capacity;
    uint64_t table_bytes;
    uint64_t block_index = old_capacity;
    uint64_t block_cluster;
    uint64_t block_offset;
    uint64_t new_table_offset;
    uint64_t table_end;
    uint64_t* new_table = NULL;
    uint64_t* old_table = disk->refcount_table;
    uint64_t index;
    img_status status;

    if (!checked_add_u64(old_clusters, 1U, &new_clusters) ||
        (new_clusters > UINT32_MAX) ||
        !checked_mul_u64(new_clusters, entries_per_table, &new_capacity) ||
        !checked_mul_u64(new_clusters, cluster_size, &table_bytes) ||
        (table_bytes > MAX_REFCOUNT_TABLE_BYTES)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    /* New refcount block plus the new table clusters must share one block. */
    if (!checked_add_u64(new_clusters, 1U, &index) ||
        (index > entries_per_block)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (!checked_mul_u64(block_index, entries_per_block, &block_cluster) ||
        !checked_mul_u64(block_cluster, cluster_size, &block_offset) ||
        (block_offset >= HOST_OFFSET_LIMIT) ||
        !checked_add_u64(block_offset, cluster_size, &new_table_offset) ||
        (new_table_offset >= HOST_OFFSET_LIMIT) ||
        !checked_add_u64(new_table_offset, table_bytes, &table_end) ||
        (table_end > HOST_OFFSET_LIMIT)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (new_capacity > (SIZE_MAX / sizeof(uint64_t))) {
        return IMG_STATUS_NO_MEMORY;
    }
    new_table = (uint64_t*)calloc((size_t)new_capacity, sizeof(uint64_t));
    if (new_table == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    memcpy(new_table, old_table, (size_t)old_capacity * sizeof(uint64_t));
    new_table[block_index] = block_offset;

    /* New refcount block cluster records itself and all new table clusters. */
    memset(disk->refcount_buf, 0, (size_t)cluster_size);
    for (index = 0U; index <= new_clusters; ++index) {
        refcount_block_set(disk->refcount_buf, index, 1U);
    }
    status = io_write(
        disk->stream,
        block_offset,
        disk->refcount_buf,
        (size_t)cluster_size);
    if (status != IMG_STATUS_OK) {
        free(new_table);
        return status;
    }

    /* Write the expanded refcount table contiguously. */
    for (index = 0U; index < new_clusters; ++index) {
        uint64_t entry_index;

        memset(disk->refcount_buf, 0, (size_t)cluster_size);
        for (entry_index = 0U; entry_index < entries_per_table; ++entry_index) {
            uint64_t table_index = (index * entries_per_table) + entry_index;

            if (new_table[table_index] != 0U) {
                write_be64(
                    disk->refcount_buf + (entry_index * 8U),
                    refcount_table_entry_encode(new_table[table_index]));
            }
        }
        status = io_write(
            disk->stream,
            new_table_offset + (index * cluster_size),
            disk->refcount_buf,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            free(new_table);
            return status;
        }
    }

    {
        uint8_t update[12];

        write_be64(update, new_table_offset);
        write_be32(update + 8U, (uint32_t)new_clusters);
        status = io_write(disk->stream, 48U, update, sizeof(update));
        if (status != IMG_STATUS_OK) {
            free(new_table);
            return status;
        }
    }

    disk->refcount_table = new_table;
    disk->refcount_table_capacity = new_capacity;
    disk->refcount_table_clusters = new_clusters;
    disk->refcount_table_offset = new_table_offset;
    disk->header.refcount_table_offset = new_table_offset;
    disk->header.refcount_table_clusters = (uint32_t)new_clusters;

    for (index = 0U; index < old_clusters; ++index) {
        uint64_t cluster_index = (old_table_offset / cluster_size) + index;

        status = disk_refcount_decrement(disk, cluster_index);
        if (status != IMG_STATUS_OK) {
            break;
        }
    }
    free(old_table);
    return status;
}

static img_status disk_alloc_cluster(image_disk* disk, uint64_t* out_offset)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;

    for (;;) {
        uint64_t block_index;
        uint64_t block_offset;
        uint64_t entry_index;
        img_status status;

        if (disk->scan_block_index >= disk->refcount_table_capacity) {
            status = disk_grow_refcount_table(disk);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            continue;
        }
        block_index = disk->scan_block_index;
        if (disk->refcount_table[block_index] == 0U) {
            status = disk_ensure_refcount_block(disk, block_index);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        block_offset = disk->refcount_table[block_index];
        status = io_read(
            disk->stream,
            block_offset,
            disk->refcount_buf,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        for (entry_index = disk->scan_entry_index;
             entry_index < entries_per_block;
             ++entry_index) {
            if (refcount_block_get(disk->refcount_buf, entry_index) == 0U) {
                uint64_t cluster_index;
                uint64_t host_offset;
                uint64_t end_offset;

                if (!checked_mul_u64(block_index, entries_per_block, &cluster_index) ||
                    !checked_add_u64(cluster_index, entry_index, &cluster_index) ||
                    !checked_mul_u64(cluster_index, cluster_size, &host_offset) ||
                    (host_offset >= HOST_OFFSET_LIMIT) ||
                    !checked_add_u64(host_offset, cluster_size, &end_offset) ||
                    (end_offset > HOST_OFFSET_LIMIT)) {
                    return IMG_STATUS_UNSUPPORTED;
                }
                refcount_block_set(disk->refcount_buf, entry_index, 1U);
                status = io_write(
                    disk->stream,
                    block_offset,
                    disk->refcount_buf,
                    (size_t)cluster_size);
                if (status != IMG_STATUS_OK) {
                    return status;
                }
                disk->scan_entry_index = entry_index + 1U;
                if (disk->scan_entry_index >= entries_per_block) {
                    disk->scan_block_index = block_index + 1U;
                    disk->scan_entry_index = 0U;
                }
                *out_offset = host_offset;
                return IMG_STATUS_OK;
            }
        }
        disk->scan_block_index = block_index + 1U;
        disk->scan_entry_index = 0U;
    }
}

static void disk_rewind_scan(image_disk* disk, uint64_t cluster_index)
{
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t block_index = cluster_index / entries_per_block;
    uint64_t entry_index = cluster_index % entries_per_block;

    if ((block_index < disk->scan_block_index) ||
        ((block_index == disk->scan_block_index) &&
         (entry_index < disk->scan_entry_index))) {
        disk->scan_block_index = block_index;
        disk->scan_entry_index = entry_index;
    }
}

static img_status disk_release_cluster(image_disk* disk, uint64_t host_offset)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t cluster_index;
    uint16_t value = 0U;
    img_status status;

    if (host_offset == 0U) {
        return IMG_STATUS_OK;
    }
    cluster_index = host_offset / cluster_size;
    status = disk_refcount_get(disk, cluster_index, &value);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (value == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = disk_refcount_set(disk, cluster_index, (uint16_t)(value - 1U));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (value == 1U) {
        /* Make newly freed clusters immediately reusable by the allocator. */
        disk_rewind_scan(disk, cluster_index);
    }
    return IMG_STATUS_OK;
}

/* Set a contiguous run of refcount entries, spanning refcount blocks if
 * needed.  Used by the contiguous allocator for L1 tables. */
static img_status disk_refcount_set_range(
    image_disk* disk,
    uint64_t start_cluster,
    uint64_t count,
    uint16_t value,
    int require_zero)
{
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t cluster = start_cluster;
    uint64_t remaining = count;

    while (remaining != 0U) {
        uint64_t block_index = cluster / entries_per_block;
        uint64_t entry_index = cluster % entries_per_block;
        uint64_t chunk = entries_per_block - entry_index;
        uint64_t index;
        uint64_t block_offset;
        img_status status;

        if (chunk > remaining) {
            chunk = remaining;
        }
        if ((block_index >= disk->refcount_table_capacity) ||
            (disk->refcount_table[block_index] == 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        block_offset = disk->refcount_table[block_index];
        status = io_read(
            disk->stream,
            block_offset,
            disk->refcount_buf,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        for (index = 0U; index < chunk; ++index) {
            uint16_t current = refcount_block_get(
                disk->refcount_buf,
                entry_index + index);

            if ((require_zero != 0) && (current != 0U)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            refcount_block_set(
                disk->refcount_buf,
                entry_index + index,
                value);
        }
        status = io_write(
            disk->stream,
            block_offset,
            disk->refcount_buf,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        cluster += chunk;
        remaining -= chunk;
    }
    return IMG_STATUS_OK;
}

static img_status disk_alloc_clusters(
    image_disk* disk,
    uint64_t count,
    uint64_t* out_offset)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t max_clusters = HOST_OFFSET_LIMIT / cluster_size;
    uint64_t run_start = 0U;
    uint64_t run_length = 0U;
    uint64_t block_index = 0U;

    if ((count == 0U) || (out_offset == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (count > max_clusters) {
        return IMG_STATUS_UNSUPPORTED;
    }
    for (;;) {
        uint64_t base_cluster;
        uint64_t entry_index;
        img_status status;

        if (block_index >= disk->refcount_table_capacity) {
            status = disk_grow_refcount_table(disk);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            continue;
        }
        if (disk->refcount_table[block_index] == 0U) {
            if (block_index == 0U) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            status = disk_ensure_refcount_block(disk, block_index);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        status = io_read(
            disk->stream,
            disk->refcount_table[block_index],
            disk->refcount_buf,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (!checked_mul_u64(block_index, entries_per_block, &base_cluster)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        for (entry_index = 0U; entry_index < entries_per_block; ++entry_index) {
            uint64_t cluster_index;

            if (!checked_add_u64(base_cluster, entry_index, &cluster_index) ||
                (cluster_index >= max_clusters)) {
                return IMG_STATUS_UNSUPPORTED;
            }
            if (refcount_block_get(disk->refcount_buf, entry_index) == 0U) {
                if (run_length == 0U) {
                    run_start = cluster_index;
                }
                run_length += 1U;
                if (run_length == count) {
                    uint64_t host_offset;
                    uint64_t end_offset;

                    if (!checked_mul_u64(run_start, cluster_size, &host_offset) ||
                        (host_offset >= HOST_OFFSET_LIMIT) ||
                        !checked_mul_u64(count, cluster_size, &end_offset) ||
                        !checked_add_u64(host_offset, end_offset, &end_offset) ||
                        (end_offset > HOST_OFFSET_LIMIT)) {
                        return IMG_STATUS_UNSUPPORTED;
                    }
                    status = disk_refcount_set_range(
                        disk,
                        run_start,
                        count,
                        1U,
                        1);
                    if (status != IMG_STATUS_OK) {
                        return status;
                    }
                    *out_offset = host_offset;
                    return IMG_STATUS_OK;
                }
            } else {
                run_length = 0U;
            }
        }
        block_index += 1U;
    }
}

static void disk_cow_l2_rollback(image_disk* disk, size_t processed)
{
    size_t entry_index;

    for (entry_index = 0U; entry_index < processed; ++entry_index) {
        uint64_t raw = read_be64(disk->cluster_buf + (entry_index * 8U));
        l2_entry descriptor;

        if (l2_decode(raw, &descriptor) != IMG_STATUS_OK) {
            continue;
        }
        if ((descriptor.kind == L2_NORMAL) ||
            ((descriptor.kind == L2_ZERO) && (descriptor.host_offset != 0U))) {
            (void)disk_release_cluster(disk, descriptor.host_offset);
        }
    }
}

static img_status disk_cow_l2_table(
    image_disk* disk,
    uint64_t l1_index,
    uint64_t old_l2_offset,
    uint64_t* new_l2_offset_out)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t new_l2_offset = 0U;
    size_t entry_index;
    size_t processed = 0U;
    img_status status;

    status = io_read(
        disk->stream,
        old_l2_offset,
        disk->cluster_buf,
        (size_t)cluster_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = disk_alloc_cluster(disk, &new_l2_offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    for (entry_index = 0U; entry_index < (size_t)disk->geometry.l2_entries; ++entry_index) {
        uint64_t raw = read_be64(disk->cluster_buf + (entry_index * 8U));
        l2_entry descriptor;

        status = l2_decode(raw, &descriptor);
        if (status != IMG_STATUS_OK) {
            disk_cow_l2_rollback(disk, processed);
            (void)disk_release_cluster(disk, new_l2_offset);
            return status;
        }
        if (descriptor.kind == L2_COMPRESSED) {
            disk_cow_l2_rollback(disk, processed);
            (void)disk_release_cluster(disk, new_l2_offset);
            return IMG_STATUS_UNSUPPORTED;
        }
        if ((descriptor.kind == L2_NORMAL) ||
            ((descriptor.kind == L2_ZERO) && (descriptor.host_offset != 0U))) {
            status = disk_refcount_increment(
                disk,
                descriptor.host_offset / cluster_size);
            if (status != IMG_STATUS_OK) {
                disk_cow_l2_rollback(disk, processed);
                (void)disk_release_cluster(disk, new_l2_offset);
                return status;
            }
            /* The copied L2 table shares the data cluster, so COPIED is clear. */
            if (descriptor.kind == L2_NORMAL) {
                write_be64(
                    disk->cluster_buf + (entry_index * 8U),
                    l2_encode_normal(descriptor.host_offset, 0));
            } else {
                write_be64(
                    disk->cluster_buf + (entry_index * 8U),
                    l2_encode_zero(descriptor.host_offset, 0));
            }
        } else if (descriptor.kind == L2_UNALLOCATED) {
            write_be64(disk->cluster_buf + (entry_index * 8U), 0U);
        }
        processed = entry_index + 1U;
    }
    status = io_write(
        disk->stream,
        new_l2_offset,
        disk->cluster_buf,
        (size_t)cluster_size);
    if (status != IMG_STATUS_OK) {
        disk_cow_l2_rollback(disk, processed);
        (void)disk_release_cluster(disk, new_l2_offset);
        return status;
    }
    status = disk_write_l1(disk, l1_index, new_l2_offset, 1);
    if (status != IMG_STATUS_OK) {
        disk_cow_l2_rollback(disk, processed);
        (void)disk_release_cluster(disk, new_l2_offset);
        return status;
    }
    status = disk_refcount_decrement(disk, old_l2_offset / cluster_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *new_l2_offset_out = new_l2_offset;
    return IMG_STATUS_OK;
}

static img_status disk_create_l2_table(
    image_disk* disk,
    uint64_t l1_index,
    uint64_t* out_l2_offset)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t new_l2_offset = 0U;
    img_status status;

    status = disk_alloc_cluster(disk, &new_l2_offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    memset(disk->cluster_buf, 0, (size_t)cluster_size);
    status = io_write(
        disk->stream,
        new_l2_offset,
        disk->cluster_buf,
        (size_t)cluster_size);
    if (status != IMG_STATUS_OK) {
        (void)disk_release_cluster(disk, new_l2_offset);
        return status;
    }
    status = disk_write_l1(disk, l1_index, new_l2_offset, 1);
    if (status != IMG_STATUS_OK) {
        (void)disk_release_cluster(disk, new_l2_offset);
        return status;
    }
    *out_l2_offset = new_l2_offset;
    return IMG_STATUS_OK;
}

static img_status disk_zero_cluster(image_disk* disk, uint64_t cluster_index)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t l1_index = cluster_index / disk->geometry.l2_entries;
    uint64_t l2_index = cluster_index % disk->geometry.l2_entries;
    int has_l2 = 0;
    uint64_t l2_offset = 0U;
    uint64_t l2_raw = 0U;
    l2_entry descriptor;
    uint16_t l2_refcount = 0U;
    img_status status;

    status = disk_read_l1(disk, l1_index, &has_l2, &l2_offset, NULL);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (has_l2 == 0) {
        if (disk->backing.format == BACKING_FORMAT_NONE) {
            /* Unallocated clusters already read as zero. */
            return IMG_STATUS_OK;
        }
        /* A discard/zero on a backed child must mask the backing file with
         * an explicit zero-plain descriptor. */
        status = disk_create_l2_table(disk, l1_index, &l2_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    } else {
        status = disk_refcount_get(disk, l2_offset / cluster_size, &l2_refcount);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (l2_refcount == 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (l2_refcount > 1U) {
            status = disk_read_l2(disk, l2_offset, l2_index, &l2_raw);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            status = l2_decode(l2_raw, &descriptor);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            if (descriptor.kind == L2_COMPRESSED) {
                return IMG_STATUS_UNSUPPORTED;
            }
            if ((descriptor.kind == L2_UNALLOCATED) &&
                (disk->backing.format == BACKING_FORMAT_NONE)) {
                /* Nothing to change, so the shared L2 table needs no COW. */
                return IMG_STATUS_OK;
            }
            if ((descriptor.kind == L2_ZERO) && (descriptor.host_offset == 0U)) {
                /* Already zero-plain, no backing fallback. */
                return IMG_STATUS_OK;
            }
            status = disk_cow_l2_table(disk, l1_index, l2_offset, &l2_offset);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
    }
    status = disk_read_l2(disk, l2_offset, l2_index, &l2_raw);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = l2_decode(l2_raw, &descriptor);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (descriptor.kind == L2_COMPRESSED) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (descriptor.kind == L2_UNALLOCATED) {
        if (disk->backing.format == BACKING_FORMAT_NONE) {
            return IMG_STATUS_OK;
        }
        return disk_write_l2(disk, l2_offset, l2_index, l2_encode_zero(0U, 0));
    }
    if ((descriptor.kind == L2_ZERO) && (descriptor.host_offset == 0U)) {
        return IMG_STATUS_OK;
    }
    if ((descriptor.kind != L2_NORMAL) && (descriptor.kind != L2_ZERO)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = disk_write_l2(
        disk,
        l2_offset,
        l2_index,
        l2_encode_zero(0U, 0));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return disk_release_cluster(disk, descriptor.host_offset);
}

static img_status disk_write_cluster_piece(
    image_disk* disk,
    uint64_t guest_offset,
    const uint8_t* data,
    size_t length,
    int known_zero)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t cluster_index = guest_offset / cluster_size;
    uint64_t in_cluster = guest_offset % cluster_size;
    uint64_t l1_index = cluster_index / disk->geometry.l2_entries;
    uint64_t l2_index = cluster_index % disk->geometry.l2_entries;
    int has_l2 = 0;
    uint64_t l2_offset = 0U;
    uint64_t l2_raw = 0U;
    l2_entry descriptor;
    uint16_t l2_refcount = 0U;
    int is_full_cluster;
    int all_zero;
    img_status status;

    if ((length == 0U) || ((uint64_t)length > (cluster_size - in_cluster))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    is_full_cluster = ((in_cluster == 0U) && ((uint64_t)length == cluster_size)) ? 1 : 0;
    if (known_zero > 0) {
        all_zero = 1;
    } else if ((known_zero < 0) && (disk_bytes_all_zero(data, length) != 0)) {
        all_zero = 1;
    } else {
        all_zero = 0;
    }
    if ((is_full_cluster != 0) && (all_zero != 0)) {
        return disk_zero_cluster(disk, cluster_index);
    }

    status = disk_read_l1(disk, l1_index, &has_l2, &l2_offset, NULL);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (has_l2 == 0) {
        if ((all_zero != 0) && (disk->backing.format == BACKING_FORMAT_NONE)) {
            return IMG_STATUS_OK;
        }
        status = disk_create_l2_table(disk, l1_index, &l2_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    } else {
        status = disk_refcount_get(disk, l2_offset / cluster_size, &l2_refcount);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (l2_refcount == 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (l2_refcount > 1U) {
            if (all_zero != 0) {
                status = disk_read_l2(disk, l2_offset, l2_index, &l2_raw);
                if (status != IMG_STATUS_OK) {
                    return status;
                }
                status = l2_decode(l2_raw, &descriptor);
                if (status != IMG_STATUS_OK) {
                    return status;
                }
                if (descriptor.kind == L2_COMPRESSED) {
                    return IMG_STATUS_UNSUPPORTED;
                }
                if (descriptor.kind == L2_ZERO) {
                    /* Already reads as zero; do not touch a shared L2 table. */
                    return IMG_STATUS_OK;
                }
                if ((descriptor.kind == L2_UNALLOCATED) &&
                    (disk->backing.format == BACKING_FORMAT_NONE)) {
                    /* Already reads as zero without a backing file. */
                    return IMG_STATUS_OK;
                }
            }
            status = disk_cow_l2_table(disk, l1_index, l2_offset, &l2_offset);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
    }

    status = disk_read_l2(disk, l2_offset, l2_index, &l2_raw);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = l2_decode(l2_raw, &descriptor);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (descriptor.kind == L2_COMPRESSED) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (descriptor.kind == L2_ZERO) {
        uint64_t new_data_offset = 0U;

        if (all_zero != 0) {
            return IMG_STATUS_OK;
        }
        status = disk_alloc_cluster(disk, &new_data_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (is_full_cluster != 0) {
            status = io_write(
                disk->stream,
                new_data_offset,
                data,
                (size_t)cluster_size);
        } else {
            memset(disk->cluster_buf, 0, (size_t)cluster_size);
            memcpy(disk->cluster_buf + (size_t)in_cluster, data, length);
            status = io_write(
                disk->stream,
                new_data_offset,
                disk->cluster_buf,
                (size_t)cluster_size);
        }
        if (status != IMG_STATUS_OK) {
            (void)disk_release_cluster(disk, new_data_offset);
            return status;
        }
        status = disk_write_l2(
            disk,
            l2_offset,
            l2_index,
            l2_encode_normal(new_data_offset, 1));
        if (status != IMG_STATUS_OK) {
            (void)disk_release_cluster(disk, new_data_offset);
            return status;
        }
        if (descriptor.host_offset != 0U) {
            return disk_release_cluster(disk, descriptor.host_offset);
        }
        return IMG_STATUS_OK;
    }
    if (descriptor.kind == L2_UNALLOCATED) {
        uint64_t new_data_offset = 0U;
        uint64_t new_raw;

        if ((all_zero != 0) && (disk->backing.format == BACKING_FORMAT_NONE)) {
            return IMG_STATUS_OK;
        }
        if (is_full_cluster == 0) {
            if (disk->backing.format != BACKING_FORMAT_NONE) {
                status = disk_read_backing_piece(
                    disk,
                    cluster_index * cluster_size,
                    disk->cluster_buf,
                    (size_t)cluster_size);
                if (status != IMG_STATUS_OK) {
                    return status;
                }
            } else {
                memset(disk->cluster_buf, 0, (size_t)cluster_size);
            }
            memcpy(disk->cluster_buf + (size_t)in_cluster, data, length);
        }
        status = disk_alloc_cluster(disk, &new_data_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (is_full_cluster != 0) {
            status = io_write(
                disk->stream,
                new_data_offset,
                data,
                (size_t)cluster_size);
        } else {
            status = io_write(
                disk->stream,
                new_data_offset,
                disk->cluster_buf,
                (size_t)cluster_size);
        }
        if (status != IMG_STATUS_OK) {
            (void)disk_release_cluster(disk, new_data_offset);
            return status;
        }
        new_raw = l2_encode_normal(new_data_offset, 1);
        status = disk_write_l2(disk, l2_offset, l2_index, new_raw);
        if (status != IMG_STATUS_OK) {
            (void)disk_release_cluster(disk, new_data_offset);
            return status;
        }
        return IMG_STATUS_OK;
    }
    if (descriptor.kind != L2_NORMAL) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    /* Normal allocated cluster. */
    {
        uint64_t old_data_offset = descriptor.host_offset;
        uint16_t data_refcount = 0U;

        status = disk_refcount_get(disk, old_data_offset / cluster_size, &data_refcount);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (data_refcount == 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (data_refcount > 1U) {
            uint64_t new_data_offset = 0U;
            uint64_t new_raw;

            status = io_read(
                disk->stream,
                old_data_offset,
                disk->cluster_buf,
                (size_t)cluster_size);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            memcpy(disk->cluster_buf + (size_t)in_cluster, data, length);
            status = disk_alloc_cluster(disk, &new_data_offset);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            status = io_write(
                disk->stream,
                new_data_offset,
                disk->cluster_buf,
                (size_t)cluster_size);
            if (status != IMG_STATUS_OK) {
                (void)disk_release_cluster(disk, new_data_offset);
                return status;
            }
            new_raw = l2_encode_normal(new_data_offset, 1);
            status = disk_write_l2(disk, l2_offset, l2_index, new_raw);
            if (status != IMG_STATUS_OK) {
                (void)disk_release_cluster(disk, new_data_offset);
                return status;
            }
            return disk_release_cluster(disk, old_data_offset);
        }
        status = io_write(
            disk->stream,
            old_data_offset + in_cluster,
            data,
            length);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (descriptor.copied == 0) {
            status = disk_write_l2(
                disk,
                l2_offset,
                l2_index,
                l2_encode_normal(old_data_offset, 1));
        }
        return status;
    }
}

static img_status disk_check_range(
    const img_io* io,
    uint64_t offset,
    uint64_t length,
    int require_data)
{
    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((length != 0U) && (require_data == 0)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return IMG_STATUS_OK;
}

static img_status io_read_callback(
    img_io* io,
    uint64_t offset,
    void* data,
    size_t length)
{
    image_disk* disk;
    uint8_t* output = (uint8_t*)data;
    img_status status;

    status = disk_check_range(io, offset, (uint64_t)length, (data != NULL) ? 1 : 0);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    disk = (image_disk*)io->context;
    return disk_read_layer(disk, offset, output, length);
}

static img_status io_write_callback(
    img_io* io,
    uint64_t offset,
    const void* data,
    size_t length)
{
    image_disk* disk;
    const uint8_t* input = (const uint8_t*)data;
    uint64_t cluster_size;
    img_status status;

    status = disk_check_range(io, offset, (uint64_t)length, (data != NULL) ? 1 : 0);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    disk = (image_disk*)io->context;
    if (disk->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    cluster_size = disk->geometry.cluster_size;
    while (length != 0U) {
        uint64_t in_cluster = offset % cluster_size;
        uint64_t remaining = cluster_size - in_cluster;
        size_t piece = (remaining < (uint64_t)length) ? (size_t)remaining : length;

        status = disk_write_cluster_piece(disk, offset, input, piece, -1);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        offset += (uint64_t)piece;
        input += piece;
        length -= piece;
    }
    return IMG_STATUS_OK;
}

static img_status io_fill_callback(
    img_io* io,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    image_disk* disk;
    uint64_t cluster_size;
    uint8_t* buffer;
    img_status status;

    status = disk_check_range(io, offset, length, 1);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    disk = (image_disk*)io->context;
    if (disk->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    cluster_size = disk->geometry.cluster_size;
    buffer = (uint8_t*)malloc((size_t)cluster_size);
    if (buffer == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    while (length != 0U) {
        uint64_t in_cluster = offset % cluster_size;
        uint64_t remaining = cluster_size - in_cluster;
        uint64_t piece = (remaining < length) ? remaining : length;

        memset(buffer, (int)value, (size_t)piece);
        status = disk_write_cluster_piece(
            disk,
            offset,
            buffer,
            (size_t)piece,
            (value == 0U) ? 1 : 0);
        if (status != IMG_STATUS_OK) {
            free(buffer);
            return status;
        }
        offset += piece;
        length -= piece;
    }
    free(buffer);
    return IMG_STATUS_OK;
}

static int disk_l1_cluster_count(
    const cluster_geometry* geometry,
    uint64_t l1_size,
    uint64_t* out_clusters)
{
    uint64_t l1_bytes;
    uint64_t clusters;

    if (!checked_mul_u64(l1_size, 8U, &l1_bytes)) {
        return 0;
    }
    clusters = l1_bytes / geometry->cluster_size;
    if ((l1_bytes % geometry->cluster_size) != 0U) {
        clusters += 1U;
    }
    if (clusters == 0U) {
        return 0;
    }
    *out_clusters = clusters;
    return 1;
}

static img_status disk_release_cluster_run(
    image_disk* disk,
    uint64_t first_cluster_offset,
    uint64_t count)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t index;

    for (index = 0U; index < count; ++index) {
        uint64_t offset;
        img_status status;

        if (!checked_mul_u64(index, cluster_size, &offset) ||
            !checked_add_u64(first_cluster_offset, offset, &offset)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        status = disk_release_cluster(disk, offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    return IMG_STATUS_OK;
}

static img_status disk_trim_free_tail(image_disk* disk)
{
    uint64_t cluster_size = disk->geometry.cluster_size;
    uint64_t entries_per_block = disk->geometry.refcount_block_entries;
    uint64_t block_index;
    uint64_t max_used = 0U;
    uint64_t end_cluster = 0U;
    uint64_t end_offset = 0U;
    uint64_t file_size = 0U;
    int found = 0;
    img_status status;

    for (block_index = 0U; block_index < disk->refcount_table_capacity; ++block_index) {
        uint64_t entry_index;

        if (disk->refcount_table[block_index] == 0U) {
            continue;
        }
        status = io_read(
            disk->stream,
            disk->refcount_table[block_index],
            disk->refcount_buf,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        for (entry_index = 0U; entry_index < entries_per_block; ++entry_index) {
            if (refcount_block_get(disk->refcount_buf, entry_index) != 0U) {
                uint64_t cluster_index;
                uint64_t base;

                if (!checked_mul_u64(block_index, entries_per_block, &base) ||
                    !checked_add_u64(base, entry_index, &cluster_index)) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                if ((found == 0) || (cluster_index > max_used)) {
                    max_used = cluster_index;
                    found = 1;
                }
            }
        }
    }
    if (found == 0) {
        return IMG_STATUS_OK;
    }
    if (!checked_add_u64(max_used, 1U, &end_cluster) ||
        !checked_mul_u64(end_cluster, cluster_size, &end_offset)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = io_size(disk->stream, &file_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (end_offset < file_size) {
        if (mkfs_file_truncate(disk->stream, end_offset) != 0) {
            return IMG_STATUS_IO_ERROR;
        }
    }
    return IMG_STATUS_OK;
}

static img_status disk_resize_shrink(image_disk* disk, uint64_t new_size)
{
    cluster_geometry* geometry = &disk->geometry;
    uint64_t cluster_size = geometry->cluster_size;
    uint64_t l2_entries = geometry->l2_entries;
    uint32_t old_l1_size = disk->header.l1_size;
    uint64_t new_l1_size = 0U;
    uint64_t old_l1_clusters = 0U;
    uint64_t new_l1_clusters = 0U;
    uint64_t first_dropped;
    uint64_t boundary_cluster = 0U;
    uint64_t boundary_split = 0U;
    uint64_t start_l1;
    int has_boundary;
    uint8_t* table_buf = NULL;
    uint64_t* release_offsets = NULL;
    uint64_t l1_index;
    img_status status = IMG_STATUS_OK;

    if (!geometry_l1_size(geometry, new_size, &new_l1_size) ||
        (new_l1_size > UINT32_MAX) ||
        !disk_l1_cluster_count(geometry, (uint64_t)old_l1_size, &old_l1_clusters) ||
        !disk_l1_cluster_count(geometry, new_l1_size, &new_l1_clusters)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    has_boundary = ((new_size % cluster_size) != 0U) ? 1 : 0;
    first_dropped = new_size / cluster_size;
    if (has_boundary != 0) {
        boundary_cluster = first_dropped;
        boundary_split = new_size % cluster_size;
        first_dropped += 1U;
    }
    start_l1 = (has_boundary != 0) ? (boundary_cluster / l2_entries)
                                   : (first_dropped / l2_entries);
    if (start_l1 > (uint64_t)old_l1_size) {
        start_l1 = (uint64_t)old_l1_size;
    }

    table_buf = (uint8_t*)malloc((size_t)cluster_size);
    release_offsets = (uint64_t*)malloc((size_t)cluster_size);
    if ((table_buf == NULL) || (release_offsets == NULL)) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }

    for (l1_index = start_l1; l1_index < (uint64_t)old_l1_size; ++l1_index) {
        int has_l2 = 0;
        int l1_copied = 0;
        uint64_t l2_offset = 0U;

        status = disk_read_l1(disk, l1_index, &has_l2, &l2_offset, &l1_copied);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        if (has_l2 == 0) {
            continue;
        }
        if (l1_index >= new_l1_size) {
            uint64_t l2_cluster = l2_offset / cluster_size;
            uint16_t l2_refcount = 0U;

            status = disk_refcount_get(disk, l2_cluster, &l2_refcount);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            if (l2_refcount == 0U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            if (l2_refcount == 1U) {
                status = io_read(
                    disk->stream,
                    l2_offset,
                    table_buf,
                    (size_t)cluster_size);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
            }
            status = disk_write_l1(disk, l1_index, 0U, 0);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            status = disk_refcount_decrement(disk, l2_cluster);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            if (l2_refcount == 1U) {
                size_t entry_index;

                for (entry_index = 0U;
                     entry_index < (size_t)l2_entries;
                     ++entry_index) {
                    uint64_t raw = read_be64(table_buf + (entry_index * 8U));
                    l2_entry descriptor;

                    status = l2_decode(raw, &descriptor);
                    if (status != IMG_STATUS_OK) {
                        goto cleanup;
                    }
                    if (descriptor.kind == L2_COMPRESSED) {
                        status = IMG_STATUS_UNSUPPORTED;
                        goto cleanup;
                    }
                    if ((descriptor.kind == L2_NORMAL) ||
                        ((descriptor.kind == L2_ZERO) &&
                         (descriptor.host_offset != 0U))) {
                        status = disk_release_cluster(disk, descriptor.host_offset);
                        if (status != IMG_STATUS_OK) {
                            goto cleanup;
                        }
                    }
                }
            }
            continue;
        }
        {
            uint64_t table_base = 0U;
            uint64_t drop_start;
            uint64_t release_count = 0U;
            uint64_t boundary_old_offset = 0U;
            uint64_t boundary_new_offset = 0U;
            uint16_t l2_refcount = 0U;
            int table_changed = 0;
            size_t entry_index;

            status = disk_refcount_get(disk, l2_offset / cluster_size, &l2_refcount);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            if (l2_refcount == 0U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            if (l2_refcount > 1U) {
                status = disk_cow_l2_table(disk, l1_index, l2_offset, &l2_offset);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
            }
            status = io_read(
                disk->stream,
                l2_offset,
                table_buf,
                (size_t)cluster_size);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            if (!checked_mul_u64(l1_index, l2_entries, &table_base)) {
                status = IMG_STATUS_UNSUPPORTED;
                goto cleanup;
            }
            if (first_dropped <= table_base) {
                drop_start = 0U;
            } else {
                drop_start = first_dropped - table_base;
            }
            if (drop_start > l2_entries) {
                drop_start = l2_entries;
            }
            for (entry_index = (size_t)drop_start;
                 entry_index < (size_t)l2_entries;
                 ++entry_index) {
                uint64_t raw = read_be64(table_buf + (entry_index * 8U));
                l2_entry descriptor;

                status = l2_decode(raw, &descriptor);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
                if (descriptor.kind == L2_COMPRESSED) {
                    status = IMG_STATUS_UNSUPPORTED;
                    goto cleanup;
                }
                if ((descriptor.kind == L2_NORMAL) ||
                    ((descriptor.kind == L2_ZERO) &&
                     (descriptor.host_offset != 0U))) {
                    release_offsets[release_count] = descriptor.host_offset;
                    release_count += 1U;
                }
                if (raw != 0U) {
                    write_be64(table_buf + (entry_index * 8U), 0U);
                    table_changed = 1;
                }
            }
            if ((has_boundary != 0) &&
                (l1_index == (boundary_cluster / l2_entries))) {
                size_t boundary_index = (size_t)(boundary_cluster % l2_entries);
                uint64_t raw = read_be64(table_buf + (boundary_index * 8U));
                l2_entry descriptor;

                status = l2_decode(raw, &descriptor);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
                if (descriptor.kind == L2_COMPRESSED) {
                    status = IMG_STATUS_UNSUPPORTED;
                    goto cleanup;
                }
                if (descriptor.kind == L2_NORMAL) {
                    uint64_t host_offset = descriptor.host_offset;
                    uint64_t tail_length = cluster_size - boundary_split;
                    uint16_t data_refcount = 0U;

                    status = disk_refcount_get(
                        disk,
                        host_offset / cluster_size,
                        &data_refcount);
                    if (status != IMG_STATUS_OK) {
                        goto cleanup;
                    }
                    if (data_refcount == 0U) {
                        status = IMG_STATUS_LAYOUT_ERROR;
                        goto cleanup;
                    }
                    if (data_refcount > 1U) {
                        uint64_t new_data_offset = 0U;

                        status = io_read(
                            disk->stream,
                            host_offset,
                            disk->cluster_buf,
                            (size_t)cluster_size);
                        if (status != IMG_STATUS_OK) {
                            goto cleanup;
                        }
                        memset(
                            disk->cluster_buf + (size_t)boundary_split,
                            0,
                            (size_t)tail_length);
                        status = disk_alloc_cluster(disk, &new_data_offset);
                        if (status != IMG_STATUS_OK) {
                            goto cleanup;
                        }
                        status = io_write(
                            disk->stream,
                            new_data_offset,
                            disk->cluster_buf,
                            (size_t)cluster_size);
                        if (status != IMG_STATUS_OK) {
                            (void)disk_release_cluster(disk, new_data_offset);
                            goto cleanup;
                        }
                        write_be64(
                            table_buf + (boundary_index * 8U),
                            l2_encode_normal(new_data_offset, 1));
                        table_changed = 1;
                        boundary_new_offset = new_data_offset;
                        boundary_old_offset = host_offset;
                    } else {
                        memset(disk->cluster_buf, 0, (size_t)tail_length);
                        status = io_write(
                            disk->stream,
                            host_offset + boundary_split,
                            disk->cluster_buf,
                            (size_t)tail_length);
                        if (status != IMG_STATUS_OK) {
                            goto cleanup;
                        }
                        if (descriptor.copied == 0) {
                            write_be64(
                                table_buf + (boundary_index * 8U),
                                l2_encode_normal(host_offset, 1));
                            table_changed = 1;
                        }
                    }
                }
            }
            if (table_changed != 0) {
                status = io_write(
                    disk->stream,
                    l2_offset,
                    table_buf,
                    (size_t)cluster_size);
                if (status != IMG_STATUS_OK) {
                    if (boundary_new_offset != 0U) {
                        (void)disk_release_cluster(disk, boundary_new_offset);
                    }
                    goto cleanup;
                }
            }
            boundary_new_offset = 0U;
            {
                uint64_t index;

                for (index = 0U; index < release_count; ++index) {
                    status = disk_release_cluster(disk, release_offsets[index]);
                    if (status != IMG_STATUS_OK) {
                        goto cleanup;
                    }
                }
            }
            if (boundary_old_offset != 0U) {
                status = disk_release_cluster(disk, boundary_old_offset);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
            }
        }
    }

    {
        image_header old_header = disk->header;

        status = disk_commit_header(
            disk,
            new_size,
            (uint32_t)new_l1_size,
            old_header.l1_table_offset,
            old_header.refcount_table_offset,
            old_header.refcount_table_clusters);
        if (status != IMG_STATUS_OK) {
            (void)disk_commit_header(
                disk,
                old_header.virtual_size,
                old_header.l1_size,
                old_header.l1_table_offset,
                old_header.refcount_table_offset,
                old_header.refcount_table_clusters);
            goto cleanup;
        }
    }
    if (new_l1_clusters < old_l1_clusters) {
        status = disk_release_cluster_run(
            disk,
            disk->header.l1_table_offset + (new_l1_clusters * cluster_size),
            old_l1_clusters - new_l1_clusters);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }
    status = disk_trim_free_tail(disk);

cleanup:
    free(table_buf);
    free(release_offsets);
    return status;
}

static img_status disk_resize_grow(image_disk* disk, uint64_t new_size)
{
    cluster_geometry* geometry = &disk->geometry;
    uint64_t cluster_size = geometry->cluster_size;
    uint32_t old_l1_size = disk->header.l1_size;
    uint64_t new_l1_size = 0U;
    uint64_t old_l1_clusters = 0U;
    uint64_t new_l1_clusters = 0U;
    uint64_t old_l1_offset = disk->header.l1_table_offset;
    img_status status;

    if (!geometry_l1_size(geometry, new_size, &new_l1_size) ||
        (new_l1_size > UINT32_MAX) ||
        !disk_l1_cluster_count(geometry, (uint64_t)old_l1_size, &old_l1_clusters) ||
        !disk_l1_cluster_count(geometry, new_l1_size, &new_l1_clusters)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (new_l1_size <= (uint64_t)old_l1_size) {
        image_header old_header = disk->header;

        status = disk_commit_header(
            disk,
            new_size,
            old_header.l1_size,
            old_header.l1_table_offset,
            old_header.refcount_table_offset,
            old_header.refcount_table_clusters);
        if (status != IMG_STATUS_OK) {
            (void)disk_commit_header(
                disk,
                old_header.virtual_size,
                old_header.l1_size,
                old_header.l1_table_offset,
                old_header.refcount_table_offset,
                old_header.refcount_table_clusters);
        }
        return status;
    }

    if (new_l1_clusters == old_l1_clusters) {
        uint64_t index = (uint64_t)old_l1_size;
        uint64_t entries_per_cluster = cluster_size / 8U;
        uint64_t bytes_per_batch;

        if (!checked_mul_u64(entries_per_cluster, 8U, &bytes_per_batch)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        while (index < new_l1_size) {
            uint64_t remaining = new_l1_size - index;
            uint64_t batch = (remaining < entries_per_cluster) ? remaining : entries_per_cluster;
            uint64_t offset;

            memset(disk->cluster_buf, 0, (size_t)(batch * 8U));
            if (!checked_mul_u64(index, 8U, &offset) ||
                !checked_add_u64(old_l1_offset, offset, &offset)) {
                return IMG_STATUS_UNSUPPORTED;
            }
            status = io_write(
                disk->stream,
                offset,
                disk->cluster_buf,
                (size_t)(batch * 8U));
            if (status != IMG_STATUS_OK) {
                return status;
            }
            index += batch;
        }
        {
            image_header old_header = disk->header;

            status = disk_commit_header(
                disk,
                new_size,
                (uint32_t)new_l1_size,
                old_header.l1_table_offset,
                old_header.refcount_table_offset,
                old_header.refcount_table_clusters);
            if (status != IMG_STATUS_OK) {
                (void)disk_commit_header(
                    disk,
                    old_header.virtual_size,
                    old_header.l1_size,
                    old_header.l1_table_offset,
                    old_header.refcount_table_offset,
                    old_header.refcount_table_clusters);
            }
        }
        return status;
    }

    {
        uint64_t new_l1_offset = 0U;
        uint64_t total_bytes = 0U;
        uint64_t old_bytes = 0U;
        uint8_t* table_buf = NULL;

        status = disk_alloc_clusters(disk, new_l1_clusters, &new_l1_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (!checked_mul_u64(new_l1_clusters, cluster_size, &total_bytes) ||
            (total_bytes > (uint64_t)SIZE_MAX) ||
            !checked_mul_u64((uint64_t)old_l1_size, 8U, &old_bytes)) {
            (void)disk_release_cluster_run(disk, new_l1_offset, new_l1_clusters);
            return IMG_STATUS_UNSUPPORTED;
        }
        table_buf = (uint8_t*)calloc(1U, (size_t)total_bytes);
        if (table_buf == NULL) {
            (void)disk_release_cluster_run(disk, new_l1_offset, new_l1_clusters);
            return IMG_STATUS_NO_MEMORY;
        }
        status = io_read(disk->stream, old_l1_offset, table_buf, (size_t)old_bytes);
        if (status != IMG_STATUS_OK) {
            free(table_buf);
            (void)disk_release_cluster_run(disk, new_l1_offset, new_l1_clusters);
            return status;
        }
        status = io_write(
            disk->stream,
            new_l1_offset,
            table_buf,
            (size_t)total_bytes);
        free(table_buf);
        if (status != IMG_STATUS_OK) {
            (void)disk_release_cluster_run(disk, new_l1_offset, new_l1_clusters);
            return status;
        }
        {
            image_header old_header = disk->header;

            status = disk_commit_header(
                disk,
                new_size,
                (uint32_t)new_l1_size,
                new_l1_offset,
                old_header.refcount_table_offset,
                old_header.refcount_table_clusters);
            if (status != IMG_STATUS_OK) {
                (void)disk_commit_header(
                    disk,
                    old_header.virtual_size,
                    old_header.l1_size,
                    old_header.l1_table_offset,
                    old_header.refcount_table_offset,
                    old_header.refcount_table_clusters);
                (void)disk_release_cluster_run(disk, new_l1_offset, new_l1_clusters);
                return status;
            }
        }
        status = disk_release_cluster_run(disk, old_l1_offset, old_l1_clusters);
        return status;
    }
}

img_status discard_range(img_io* io, uint64_t offset, uint64_t length)
{
    image_disk* disk;
    uint64_t cluster_size;
    uint64_t end_offset;
    uint64_t start_cluster;
    uint64_t cluster_count;
    uint64_t index;
    img_status status;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    disk = (image_disk*)io->context;
    if ((disk->read_only != 0) || (disk_state_supported(disk) == 0)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    cluster_size = disk->geometry.cluster_size;
    end_offset = offset + length;
    if ((offset % cluster_size) != 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((length % cluster_size) != 0U) {
        /* QEMU-style tail exception: only a discard ending exactly at the
         * logical end of a non-cluster-multiple virtual disk may cover the
         * final partial cluster. */
        if ((end_offset != io->size_bytes) ||
            ((io->size_bytes % cluster_size) == 0U)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        cluster_count = (length / cluster_size) + 1U;
    } else {
        cluster_count = length / cluster_size;
    }
    start_cluster = offset / cluster_size;
    for (index = 0U; index < cluster_count; ++index) {
        uint64_t cluster_index;

        if (!checked_add_u64(start_cluster, index, &cluster_index)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        status = disk_zero_cluster(disk, cluster_index);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    return IMG_STATUS_OK;
}

static img_status io_resize_callback(img_io* io, uint64_t size_bytes)
{
    image_disk* disk;
    uint64_t needed_l1_size = 0U;
    img_status status;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    disk = (image_disk*)io->context;
    if ((disk->read_only != 0) || (disk_state_supported(disk) == 0)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (disk->backing.format != BACKING_FORMAT_NONE) {
        /* Resizing an overlay would have to adjust a backing relationship
         * defined by the parent; keep it unsupported and leave the image and
         * its parents untouched. */
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((size_bytes == 0U) ||
        ((size_bytes % 512U) != 0U) ||
        (size_bytes > (uint64_t)INT64_MAX)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!geometry_l1_size(&disk->geometry, size_bytes, &needed_l1_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (size_bytes == disk->header.virtual_size) {
        return IMG_STATUS_OK;
    }
    if (size_bytes > disk->header.virtual_size) {
        status = disk_resize_grow(disk, size_bytes);
    } else {
        status = disk_resize_shrink(disk, size_bytes);
    }
    if (status == IMG_STATUS_OK) {
        io->size_bytes = disk->header.virtual_size;
    }
    return status;
}

static img_status io_flush_callback(img_io* io)
{
    image_disk* disk;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    disk = (image_disk*)io->context;
    if (disk->read_only != 0) {
        return IMG_STATUS_OK;
    }
    return io_sync(disk->stream);
}

static void io_close_callback(img_io* io)
{
    image_disk* disk;

    if (io == NULL) {
        return;
    }
    disk = (image_disk*)io->context;
    if (disk != NULL) {
        disk_reset(disk);
        free(disk);
    }
    memset(io, 0, sizeof(*io));
}

typedef struct chain_context {
    path_identity visited[BACKING_CHAIN_MAX_DEPTH];
    uint32_t count;
} chain_context;

static int chain_contains(
    const chain_context* chain,
    const path_identity* identity)
{
    uint32_t index;

    for (index = 0U; index < chain->count; ++index) {
        if (path_policy_identity_equal(&chain->visited[index], identity) != 0) {
            return 1;
        }
    }
    return 0;
}

static img_status open_level(
    const char* image_path,
    FILE* stream,
    uint64_t host_file_size,
    int read_only,
    uint32_t depth,
    chain_context* chain,
    image_disk** out_disk)
{
    image_disk* disk;
    img_status status;

    *out_disk = NULL;
    disk = (image_disk*)calloc(1U, sizeof(*disk));
    if (disk == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    disk->stream = stream;
    disk->read_only = read_only;
    status = header_read(
        stream,
        host_file_size,
        &disk->header,
        &disk->geometry);
    if (status != IMG_STATUS_OK) {
        goto fail;
    }
    status = validate_image(
        stream,
        host_file_size,
        &disk->header,
        &disk->geometry,
        &disk->refcount_table,
        &disk->refcount_table_capacity);
    if (status != IMG_STATUS_OK) {
        goto fail;
    }
    disk->refcount_table_clusters = disk->header.refcount_table_clusters;
    disk->refcount_table_offset = disk->header.refcount_table_offset;
    disk->scan_block_index = 0U;
    disk->scan_entry_index = 0U;
    status = disk_allocate_buffers(disk);
    if (status != IMG_STATUS_OK) {
        goto fail;
    }
    if (disk->header.backing.present != 0) {
        char normalized[PATH_POLICY_NAME_MAX + 1U];
        FILE* parent_stream = NULL;
        path_identity parent_identity;
        char* parent_path = NULL;
        uint64_t parent_size = 0U;
        backing_format_kind format = disk->header.backing.format;

        if (format == BACKING_FORMAT_NONE) {
            /* A backing reference without a declared backing format is
             * rejected instead of probing the backing file contents. */
            status = IMG_STATUS_UNSUPPORTED;
            goto fail;
        }
        if (depth >= BACKING_CHAIN_MAX_DEPTH) {
            status = IMG_STATUS_UNSUPPORTED;
            goto fail;
        }
        status = path_policy_normalize_relative(
            disk->header.backing.name,
            disk->header.backing.name_size,
            normalized,
            sizeof(normalized));
        if (status != IMG_STATUS_OK) {
            goto fail;
        }
        status = path_policy_open_relative_readonly(
            image_path,
            disk->header.backing.name,
            disk->header.backing.name_size,
            &parent_stream,
            &parent_identity,
            &parent_path);
        if (status != IMG_STATUS_OK) {
            goto fail;
        }
        if ((chain_contains(chain, &parent_identity) != 0) ||
            (chain->count >= BACKING_CHAIN_MAX_DEPTH)) {
            (void)fclose(parent_stream);
            free(parent_path);
            status = IMG_STATUS_UNSUPPORTED;
            goto fail;
        }
        chain->visited[chain->count] = parent_identity;
        chain->count += 1U;
        if (mkfs_file_size(parent_stream, &parent_size) != 0) {
            (void)fclose(parent_stream);
            free(parent_path);
            status = IMG_STATUS_IO_ERROR;
            goto fail;
        }
        if (format == BACKING_FORMAT_RAW) {
            disk->backing.format = BACKING_FORMAT_RAW;
            disk->backing.raw_stream = parent_stream;
            disk->backing.raw_size = parent_size;
            disk->backing.identity = parent_identity;
            free(parent_path);
            parent_path = NULL;
        } else {
            image_disk* parent_disk = NULL;

            status = open_level(
                parent_path,
                parent_stream,
                parent_size,
                1,
                depth + 1U,
                chain,
                &parent_disk);
            free(parent_path);
            parent_path = NULL;
            if (status != IMG_STATUS_OK) {
                goto fail;
            }
            disk->backing.format = BACKING_FORMAT_QCOW2;
            disk->backing.qcow2 = parent_disk;
            disk->backing.identity = parent_identity;
        }
    }
    *out_disk = disk;
    return IMG_STATUS_OK;

fail:
    disk_reset(disk);
    free(disk);
    return status;
}

static img_status open_existing_stream(
    const char* path,
    FILE* stream,
    uint64_t host_file_size,
    int read_only,
    img_io* out_io)
{
    chain_context chain;
    image_disk* disk = NULL;
    path_identity top_identity;
    img_status status;

    memset(&chain, 0, sizeof(chain));
    status = path_policy_stream_identity(stream, &top_identity);
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }
    chain.visited[0] = top_identity;
    chain.count = 1U;
    status = open_level(
        path,
        stream,
        host_file_size,
        read_only,
        1U,
        &chain,
        &disk);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    memset(out_io, 0, sizeof(*out_io));
    out_io->context = disk;
    out_io->size_bytes = disk->header.virtual_size;
    out_io->read_at = io_read_callback;
    out_io->write_at = io_write_callback;
    out_io->fill_range = io_fill_callback;
    out_io->resize = io_resize_callback;
    out_io->flush = io_flush_callback;
    out_io->close = io_close_callback;
    return IMG_STATUS_OK;
}

static img_status open_backing_for_create(
    const char* image_path,
    FILE* image_stream,
    const prepare_context* context,
    backing_source* out_source)
{
    chain_context chain;
    path_identity new_identity;
    FILE* parent_stream = NULL;
    path_identity parent_identity;
    char* parent_path = NULL;
    uint64_t parent_size = 0U;
    img_status status;

    memset(out_source, 0, sizeof(*out_source));
    memset(&chain, 0, sizeof(chain));
    status = path_policy_stream_identity(image_stream, &new_identity);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    chain.visited[0] = new_identity;
    chain.count = 1U;
    status = path_policy_open_relative_readonly(
        image_path,
        (const uint8_t*)context->backing_name,
        context->backing_name_length,
        &parent_stream,
        &parent_identity,
        &parent_path);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (context->backing_path != NULL) {
        FILE* trusted_stream = NULL;
        path_identity trusted_identity;

        status = path_policy_open_readonly(
            context->backing_path,
            &trusted_stream,
            &trusted_identity);
        if (status != IMG_STATUS_OK) {
            (void)fclose(parent_stream);
            free(parent_path);
            return status;
        }
        (void)fclose(trusted_stream);
        if (path_policy_identity_equal(&trusted_identity, &parent_identity) == 0) {
            (void)fclose(parent_stream);
            free(parent_path);
            return IMG_STATUS_UNSUPPORTED;
        }
    }
    if ((path_policy_identity_equal(&new_identity, &parent_identity) != 0) ||
        (chain_contains(&chain, &parent_identity) != 0)) {
        (void)fclose(parent_stream);
        free(parent_path);
        return IMG_STATUS_UNSUPPORTED;
    }
    chain.visited[chain.count] = parent_identity;
    chain.count += 1U;
    if (mkfs_file_size(parent_stream, &parent_size) != 0) {
        (void)fclose(parent_stream);
        free(parent_path);
        return IMG_STATUS_IO_ERROR;
    }
    if (context->backing_format == BACKING_FORMAT_RAW) {
        free(parent_path);
        out_source->format = BACKING_FORMAT_RAW;
        out_source->raw_stream = parent_stream;
        out_source->raw_size = parent_size;
        out_source->identity = parent_identity;
        return IMG_STATUS_OK;
    }
    {
        image_disk* parent_disk = NULL;

        status = open_level(
            parent_path,
            parent_stream,
            parent_size,
            1,
            2U,
            &chain,
            &parent_disk);
        free(parent_path);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        out_source->format = BACKING_FORMAT_QCOW2;
        out_source->qcow2 = parent_disk;
        out_source->identity = parent_identity;
        return IMG_STATUS_OK;
    }
}

static void cleanup_created_image(
    const char* path,
    FILE* stream,
    int existed_before)
{
    if (existed_before != 0) {
        (void)mkfs_file_truncate(stream, 0U);
    }
    (void)fclose(stream);
    if (existed_before == 0) {
        (void)io_remove(path);
    }
}

static const char* path_basename_any(const char* path)
{
    const char* base = path;
    const char* cursor;

    for (cursor = path; *cursor != '\0'; ++cursor) {
        if ((*cursor == '/') || (*cursor == '\\')) {
            base = cursor + 1U;
        }
    }
    return base;
}

static img_status parse_backing_options(
    const open_options* options,
    prepare_context* context)
{
    const char* backing_file;
    const char* backing_format;
    uint64_t backing_offset = 0U;
    size_t name_length;
    img_status status;

    if ((options == NULL) ||
        ((options->backing_file == NULL) &&
         (options->backing_format == NULL) &&
         (options->backing_path == NULL))) {
        return IMG_STATUS_OK;
    }
    backing_file = options->backing_file;
    backing_format = options->backing_format;
    if ((backing_format == NULL) || (backing_format[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = backing_format_parse(
        (const uint8_t*)backing_format,
        (uint32_t)strlen(backing_format),
        &context->backing_format);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((backing_file == NULL) || (backing_file[0] == '\0')) {
        if ((options->backing_path == NULL) || (options->backing_path[0] == '\0')) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        backing_file = path_basename_any(options->backing_path);
    }
    name_length = strlen(backing_file);
    if ((name_length == 0U) || (name_length > BACKING_NAME_MAX)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = path_policy_normalize_relative(
        (const uint8_t*)backing_file,
        name_length,
        context->backing_name,
        sizeof(context->backing_name));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    context->backing_name_length = (uint32_t)strlen(context->backing_name);
    if (!overlay_header_layout(
            &context->geometry,
            context->backing_format,
            context->backing_name_length,
            &backing_offset)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context->has_backing = 1;
    context->backing_path = options->backing_path;
    return IMG_STATUS_OK;
}

img_status open_with_options(
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    const open_options* options,
    img_io* out_io)
{
    prepare_context context;
    uint32_t cluster_size;
    uint32_t cluster_bits = 0U;
    FILE* stream = NULL;
    uint64_t host_size = 0U;
    int initialize = 0;
    int existed_before = 0;
    img_io io;
    img_status status;

    if ((path == NULL) || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));
    memset(&context, 0, sizeof(context));
    context.pending_backing.format = BACKING_FORMAT_NONE;
    if ((sector_size != 0U) && (sector_size != 512U)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    cluster_size = DEFAULT_CLUSTER_SIZE;
    if (options != NULL) {
        if (options->struct_size != (uint32_t)sizeof(open_options)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        if (options->cluster_size != 0U) {
            cluster_size = options->cluster_size;
        }
    }
    if (!cluster_size_to_bits(cluster_size, &cluster_bits) ||
        !geometry_init(cluster_bits, &context.geometry)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context.cluster_bits = cluster_bits;
    context.create_size_bytes = create_size_bytes;
    status = parse_backing_options(options, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (((open_flags & IMG_OPEN_FLAG_ALLOW_CREATE) != 0U) &&
        ((open_flags & IMG_OPEN_FLAG_MUST_CREATE) == 0U)) {
        FILE* probe = NULL;

        if (mkfs_open_existing(path, 1, &probe) == IMG_STATUS_OK) {
            existed_before = 1;
            (void)fclose(probe);
        }
    }

    status = mkfs_open_image(
        path,
        open_flags,
        prepare_create,
        &context,
        &stream,
        &host_size,
        &initialize);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (initialize != 0) {
        image_disk* disk = NULL;
        int read_only = (open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;

        (void)read_only;
        if ((context.plan_ready == 0) ||
            !plan_blank_layout(
                &context.geometry,
                create_size_bytes,
                &context.plan)) {
            cleanup_created_image(path, stream, existed_before);
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        if (context.has_backing != 0) {
            status = open_backing_for_create(
                path,
                stream,
                &context,
                &context.pending_backing);
            if (status != IMG_STATUS_OK) {
                cleanup_created_image(path, stream, existed_before);
                return status;
            }
        }
        disk = (image_disk*)calloc(1U, sizeof(*disk));
        if (disk == NULL) {
            backing_source_reset(&context.pending_backing);
            cleanup_created_image(path, stream, existed_before);
            return IMG_STATUS_NO_MEMORY;
        }
        status = disk_create_write(&context, stream, disk);
        if (status != IMG_STATUS_OK) {
            disk_reset(disk);
            free(disk);
            backing_source_reset(&context.pending_backing);
            cleanup_created_image(path, stream, existed_before);
            return status;
        }
        memset(&io, 0, sizeof(io));
        io.context = disk;
        io.size_bytes = disk->header.virtual_size;
        io.read_at = io_read_callback;
        io.write_at = io_write_callback;
        io.fill_range = io_fill_callback;
        io.resize = io_resize_callback;
        io.flush = io_flush_callback;
        io.close = io_close_callback;
        *out_io = io;
        return IMG_STATUS_OK;
    }

    status = open_existing_stream(
        path,
        stream,
        host_size,
        (open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U,
        out_io);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return IMG_STATUS_OK;
}
