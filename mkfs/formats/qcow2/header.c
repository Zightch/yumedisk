#include "header.h"

#include "endian.h"
#include "io.h"

#include <stdlib.h>
#include <string.h>

#define EXT_FEATURE_NAME_TABLE 0x6803f857u
#define EXT_BITMAPS 0x23852875u
#define EXT_CRYPTO_HEADER 0x0537be77u
#define EXT_EXTERNAL_DATA 0x44415441u

typedef struct seen_types {
    uint32_t* items;
    size_t count;
    size_t capacity;
} seen_types;

static void seen_types_free(seen_types* seen)
{
    free(seen->items);
    seen->items = NULL;
    seen->count = 0U;
    seen->capacity = 0U;
}

static img_status seen_types_add(seen_types* seen, uint32_t type)
{
    size_t index;

    for (index = 0U; index < seen->count; ++index) {
        if (seen->items[index] == type) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if (seen->count == seen->capacity) {
        size_t next_capacity = (seen->capacity == 0U) ? 16U : (seen->capacity * 2U);
        uint32_t* next_items;

        if (next_capacity < seen->capacity) {
            return IMG_STATUS_NO_MEMORY;
        }
        next_items = (uint32_t*)realloc(seen->items, next_capacity * sizeof(uint32_t));
        if (next_items == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        seen->items = next_items;
        seen->capacity = next_capacity;
    }
    seen->items[seen->count] = type;
    seen->count += 1U;
    return IMG_STATUS_OK;
}

static img_status scan_extensions(
    FILE* stream,
    uint64_t file_size,
    image_header* header,
    const cluster_geometry* geometry)
{
    uint64_t extension_end_offset;
    uint64_t extension_bytes;
    uint8_t* buffer;
    size_t position = 0U;
    size_t length;
    int saw_end = 0;
    seen_types seen;
    img_status status;

    memset(&seen, 0, sizeof(seen));
    if ((header->header_length > geometry->cluster_size) || (file_size < header->header_length)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    extension_end_offset = geometry->cluster_size;
    if (header->backing_file_offset != 0U) {
        if (header->backing_file_offset > geometry->cluster_size) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        extension_end_offset = header->backing_file_offset;
    }
    if (header->header_length > extension_end_offset) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    extension_bytes = extension_end_offset - header->header_length;
    if (extension_bytes < 8U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (extension_bytes > (uint64_t)SIZE_MAX) {
        return IMG_STATUS_NO_MEMORY;
    }
    length = (size_t)extension_bytes;
    buffer = (uint8_t*)malloc(length);
    if (buffer == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    status = io_read(stream, header->header_length, buffer, length);
    if (status != IMG_STATUS_OK) {
        free(buffer);
        return status;
    }

    while (position < length) {
        uint32_t type;
        uint32_t data_length;
        uint64_t padded;
        size_t data_start;
        size_t data_end;
        size_t next_position;

        if ((length - position) < 8U) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        type = read_be32(buffer + position);
        data_length = read_be32(buffer + position + 4U);
        if (type == EXT_END) {
            if (data_length != 0U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            saw_end = 1;
            break;
        }
        data_start = position + 8U;
        if ((uint64_t)data_length > (uint64_t)(length - data_start)) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        data_end = data_start + (size_t)data_length;
        if (!align_up_u64((uint64_t)data_length, 8U, &padded) ||
            (padded > (uint64_t)(length - data_start))) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        next_position = data_start + (size_t)padded;
        if (data_end < next_position) {
            size_t pad_index;

            for (pad_index = data_end; pad_index < next_position; ++pad_index) {
                if (buffer[pad_index] != 0U) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
            }
        }
        status = seen_types_add(&seen, type);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }

        switch (type) {
        case EXT_FEATURE_NAME_TABLE:
            if ((data_length == 0U) || ((data_length % 48U) != 0U)) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            break;
        case EXT_BITMAPS:
            if (data_length != 24U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            {
                uint32_t nb_bitmaps = read_be32(buffer + data_start);
                uint32_t reserved = read_be32(buffer + data_start + 4U);
                uint64_t directory_size = read_be64(buffer + data_start + 8U);
                uint64_t directory_offset = read_be64(buffer + data_start + 16U);

                if ((reserved != 0U) || (nb_bitmaps == 0U) || (nb_bitmaps > 65535U) ||
                    (directory_size == 0U) || (directory_size > 64ULL * 1024ULL * 1024ULL) ||
                    ((directory_offset % geometry->cluster_size) != 0U) ||
                    (directory_offset >= HOST_OFFSET_LIMIT)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
            }
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        case EXT_CRYPTO_HEADER:
            if (data_length != 16U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            if (header->crypt_method != 2U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        case EXT_EXTERNAL_DATA:
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        case EXT_BACKING_FORMAT:
            {
                backing_format_kind format = BACKING_FORMAT_NONE;

                status = backing_format_parse(buffer + data_start, data_length, &format);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
                header->backing.format = format;
            }
            break;
        default:
            break;
        }
        position = next_position;
    }

    if (!saw_end) {
        status = IMG_STATUS_LAYOUT_ERROR;
        goto cleanup;
    }
    if ((header->backing.present == 0) &&
        (header->backing.format != BACKING_FORMAT_NONE)) {
        /* A backing format without a backing file name is rejected rather
         * than silently ignored. */
        status = IMG_STATUS_UNSUPPORTED;
        goto cleanup;
    }
    status = IMG_STATUS_OK;

cleanup:
    seen_types_free(&seen);
    free(buffer);
    return status;
}

img_status header_read(
    FILE* stream,
    uint64_t file_size,
    image_header* out_header,
    cluster_geometry* out_geometry)
{
    uint8_t header_bytes[HEADER_V3_SIZE];
    size_t available;
    uint32_t magic;
    uint32_t version;
    image_header header;
    cluster_geometry geometry;
    uint64_t l1_bytes;
    uint64_t l1_clusters;
    uint64_t refcount_table_bytes;
    uint64_t offset;
    uint64_t minimum_l1_size;
    img_status status;

    if ((stream == NULL) || (out_header == NULL) || (out_geometry == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(&header, 0, sizeof(header));
    memset(&geometry, 0, sizeof(geometry));
    if (file_size < 8U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    {
        uint8_t prefix[8];

        status = io_read(stream, 0U, prefix, sizeof(prefix));
        if (status != IMG_STATUS_OK) {
            return status;
        }
        magic = read_be32(prefix);
        version = read_be32(prefix + 4U);
    }
    if (magic != MAGIC) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (version != VERSION_3) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (file_size < HEADER_V3_MIN_SIZE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    memset(header_bytes, 0, sizeof(header_bytes));
    available = (file_size < HEADER_V3_SIZE)
        ? (size_t)file_size
        : (size_t)HEADER_V3_SIZE;
    status = io_read(stream, 0U, header_bytes, available);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    header.backing_file_offset = read_be64(header_bytes + 8U);
    header.backing_file_size = read_be32(header_bytes + 16U);
    header.cluster_bits = read_be32(header_bytes + 20U);
    header.virtual_size = read_be64(header_bytes + 24U);
    header.crypt_method = read_be32(header_bytes + 32U);
    header.l1_size = read_be32(header_bytes + 36U);
    header.l1_table_offset = read_be64(header_bytes + 40U);
    header.refcount_table_offset = read_be64(header_bytes + 48U);
    header.refcount_table_clusters = read_be32(header_bytes + 56U);
    header.nb_snapshots = read_be32(header_bytes + 60U);
    header.snapshots_offset = read_be64(header_bytes + 64U);
    header.incompatible_features = read_be64(header_bytes + 72U);
    header.compatible_features = read_be64(header_bytes + 80U);
    header.autoclear_features = read_be64(header_bytes + 88U);
    header.refcount_order = read_be32(header_bytes + 96U);
    header.header_length = read_be32(header_bytes + 100U);

    if (!geometry_init(header.cluster_bits, &geometry)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header.header_length < HEADER_V3_MIN_SIZE) ||
        ((header.header_length % 8U) != 0U) ||
        ((uint64_t)header.header_length > geometry.cluster_size) ||
        ((uint64_t)header.header_length > file_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header.header_length > 104U) {
        size_t index;

        header.compression_type = header_bytes[104];
        for (index = 105U; index < HEADER_V3_SIZE; ++index) {
            if (header_bytes[index] != 0U) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
    }
    if (header.virtual_size == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header.virtual_size % 512U) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header.virtual_size > (uint64_t)INT64_MAX) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header.compression_type != 0U) {
        if (header.compression_type == 1U) {
            return IMG_STATUS_UNSUPPORTED;
        }
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header.refcount_order > 6U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header.refcount_order != REFCOUNT_ORDER_PHASE1) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header.backing_file_offset == 0U) {
        if (header.backing_file_size != 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    } else {
        uint64_t backing_end;

        if ((header.backing_file_offset >= geometry.cluster_size) ||
            (header.backing_file_size == 0U) ||
            (header.backing_file_size > BACKING_NAME_MAX) ||
            (header.backing_file_offset < header.header_length) ||
            !checked_add_u64(
                header.backing_file_offset,
                header.backing_file_size,
                &backing_end) ||
            (backing_end > geometry.cluster_size) ||
            (backing_end > file_size)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        header.backing.present = 1;
        header.backing.name_size = header.backing_file_size;
    }
    if (header.crypt_method > 2U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header.crypt_method != 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header.incompatible_features != 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header.compatible_features != 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header.autoclear_features != 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header.nb_snapshots != 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header.snapshots_offset != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (header.l1_size == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    l1_bytes = (uint64_t)header.l1_size * 8U;
    if (l1_bytes > MAX_L1_BYTES) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header.l1_table_offset % geometry.cluster_size) != 0U ||
        (header.l1_table_offset < geometry.cluster_size) ||
        (header.l1_table_offset >= HOST_OFFSET_LIMIT)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!checked_add_u64(header.l1_table_offset, l1_bytes, &offset) ||
        (offset > file_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!geometry_l1_size(&geometry, header.virtual_size, &minimum_l1_size) ||
        ((uint64_t)header.l1_size < minimum_l1_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!geometry_l1_clusters(&geometry, header.l1_size, &l1_clusters) ||
        !checked_add_u64(
            header.l1_table_offset,
            l1_clusters * geometry.cluster_size,
            &offset) ||
        (offset > HOST_OFFSET_LIMIT)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (header.refcount_table_clusters == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!checked_mul_u64(
            header.refcount_table_clusters,
            geometry.cluster_size,
            &refcount_table_bytes) ||
        (refcount_table_bytes > MAX_REFCOUNT_TABLE_BYTES)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header.refcount_table_offset % geometry.cluster_size) != 0U ||
        (header.refcount_table_offset < geometry.cluster_size) ||
        (header.refcount_table_offset >= HOST_OFFSET_LIMIT)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!checked_add_u64(header.refcount_table_offset, refcount_table_bytes, &offset) ||
        (offset > file_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (file_size < geometry.cluster_size) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = scan_extensions(stream, file_size, &header, &geometry);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (header.backing.present != 0) {
        status = io_read(
            stream,
            header.backing_file_offset,
            header.backing.name,
            header.backing.name_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }

    *out_header = header;
    *out_geometry = geometry;
    return IMG_STATUS_OK;
}

void header_encode(const image_header* header, uint8_t out_bytes[HEADER_V3_SIZE])
{
    memset(out_bytes, 0, HEADER_V3_SIZE);
    write_be32(out_bytes + 0U, MAGIC);
    write_be32(out_bytes + 4U, VERSION_3);
    write_be64(out_bytes + 8U, header->backing_file_offset);
    write_be32(out_bytes + 16U, header->backing_file_size);
    write_be32(out_bytes + 20U, header->cluster_bits);
    write_be64(out_bytes + 24U, header->virtual_size);
    write_be32(out_bytes + 32U, header->crypt_method);
    write_be32(out_bytes + 36U, header->l1_size);
    write_be64(out_bytes + 40U, header->l1_table_offset);
    write_be64(out_bytes + 48U, header->refcount_table_offset);
    write_be32(out_bytes + 56U, header->refcount_table_clusters);
    write_be32(out_bytes + 60U, header->nb_snapshots);
    write_be64(out_bytes + 64U, header->snapshots_offset);
    write_be64(out_bytes + 72U, header->incompatible_features);
    write_be64(out_bytes + 80U, header->compatible_features);
    write_be64(out_bytes + 88U, header->autoclear_features);
    write_be32(out_bytes + 96U, header->refcount_order);
    write_be32(out_bytes + 100U, header->header_length);
    out_bytes[104] = header->compression_type;
}

img_status header_write_resize_fields(FILE* stream, const image_header* header)
{
    uint8_t bytes[HEADER_V3_SIZE];

    if ((stream == NULL) || (header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    header_encode(header, bytes);
    return io_write(stream, 24U, bytes + 24U, 40U);
}
