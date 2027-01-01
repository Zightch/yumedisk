#include "internal.h"

#include "../common/img_status_map.h"

#include "../common/file_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int vmdk_contains_ascii_ci(
    const unsigned char* data,
    size_t length,
    const char* needle)
{
    size_t needle_length = strlen(needle);
    size_t index;

    if ((needle_length == 0U) || (length < needle_length)) {
        return 0;
    }
    for (index = 0U; index <= (length - needle_length); ++index) {
        size_t part;

        for (part = 0U; part < needle_length; ++part) {
            unsigned char byte = data[index + part];
            char lowered = vmdk_ascii_lower((char)byte);

            if (lowered != needle[part]) {
                break;
            }
        }
        if (part == needle_length) {
            return 1;
        }
    }
    return 0;
}

static int vmdk_looks_like_descriptor(const unsigned char* raw, size_t length)
{
    size_t start = 0U;

    if ((length >= 3U) && (raw[0] == 0xefU) && (raw[1] == 0xbbU) && (raw[2] == 0xbfU)) {
        start = 3U;
    }
    while (start < length) {
        unsigned char byte = raw[start];

        if ((byte != ' ') && (byte != '\t') && (byte != '\r') && (byte != '\n')) {
            break;
        }
        start += 1U;
    }
    if (start >= length) {
        return 0;
    }
    if ((raw[start] < 0x20U) || (raw[start] == 0x7fU)) {
        return 0;
    }
    return vmdk_contains_ascii_ci(raw, length, "disk descriptorfile") ||
           vmdk_contains_ascii_ci(raw, length, "createtype") ||
           vmdk_contains_ascii_ci(raw, length, "version=");
}

static int vmdk_extent_type_is_unsupported_feature(const char* type)
{
    static const char* const unsupported_types[] = {
        "zero",
        "vmfs",
        "vmfssparse",
        "sesparse",
        "vmfsrdm",
        "vmfsraw"
    };
    size_t index;

    for (index = 0U;
         index < (sizeof(unsupported_types) / sizeof(unsupported_types[0]));
         ++index) {
        if (strcmp(type, unsupported_types[index]) == 0) {
            return 1;
        }
    }
    return 0;
}

static img_status vmdk_validate_base_descriptor(const vmdk_descriptor* descriptor)
{
    if (descriptor->version != 1U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (descriptor->has_change_track_path != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_validate_monolithic_descriptor(
    const vmdk_descriptor* descriptor,
    uint64_t capacity_sectors)
{
    const vmdk_extent_desc* extent;
    img_status status;

    status = vmdk_validate_base_descriptor(descriptor);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (strcmp(descriptor->create_type, "monolithicsparse") != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (descriptor->extent_count != 1U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    extent = &descriptor->extents[0];
    if (extent->access != VMDK_ACCESS_RW) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (strcmp(extent->type, "sparse") != 0) {
        if ((strcmp(extent->type, "flat") == 0) ||
            (vmdk_extent_type_is_unsupported_feature(extent->type) != 0)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (extent->has_offset != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (extent->size_sectors != capacity_sectors) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_validate_standalone_descriptor(
    const vmdk_descriptor* descriptor,
    int* out_expect_sparse,
    uint64_t* out_capacity_sectors)
{
    int expect_sparse;
    int single_extent;
    uint64_t total_sectors = 0U;
    uint32_t index;
    img_status status;

    status = vmdk_validate_base_descriptor(descriptor);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (strcmp(descriptor->create_type, "monolithicflat") == 0) {
        expect_sparse = 0;
        single_extent = 1;
    } else if ((strcmp(descriptor->create_type, "twogbmaxextentsparse") == 0) ||
               (strcmp(descriptor->create_type, "2gbmaxextentsparse") == 0)) {
        expect_sparse = 1;
        single_extent = 0;
    } else if ((strcmp(descriptor->create_type, "twogbmaxextentflat") == 0) ||
               (strcmp(descriptor->create_type, "2gbmaxextentflat") == 0)) {
        expect_sparse = 0;
        single_extent = 0;
    } else {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (descriptor->extent_count == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((single_extent != 0) && (descriptor->extent_count != 1U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    for (index = 0U; index < descriptor->extent_count; ++index) {
        const vmdk_extent_desc* extent = &descriptor->extents[index];

        if (extent->access != VMDK_ACCESS_RW) {
            return IMG_STATUS_UNSUPPORTED;
        }
        if ((extent->size_sectors == 0U) ||
            (vmdk_sectors_to_bytes(extent->size_sectors, NULL) == 0)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (expect_sparse != 0) {
            if (strcmp(extent->type, "sparse") != 0) {
                if (strcmp(extent->type, "flat") == 0) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                if (vmdk_extent_type_is_unsupported_feature(extent->type) != 0) {
                    return IMG_STATUS_UNSUPPORTED;
                }
                return IMG_STATUS_LAYOUT_ERROR;
            }
            if (extent->has_offset != 0) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
        } else {
            if (strcmp(extent->type, "flat") != 0) {
                if (strcmp(extent->type, "sparse") == 0) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                if (vmdk_extent_type_is_unsupported_feature(extent->type) != 0) {
                    return IMG_STATUS_UNSUPPORTED;
                }
                return IMG_STATUS_LAYOUT_ERROR;
            }
            if (extent->has_offset != 0) {
                uint64_t offset_bytes = 0U;
                uint64_t size_bytes = 0U;

                if ((vmdk_sectors_to_bytes(
                         extent->offset_sectors,
                         &offset_bytes) == 0) ||
                    (vmdk_sectors_to_bytes(
                         extent->size_sectors,
                         &size_bytes) == 0) ||
                    (offset_bytes > (UINT64_MAX - size_bytes))) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
            }
        }
        if (total_sectors > (UINT64_MAX - extent->size_sectors)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        total_sectors += extent->size_sectors;
        if (vmdk_sectors_to_bytes(total_sectors, NULL) == 0) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }

    *out_expect_sparse = expect_sparse;
    *out_capacity_sectors = total_sectors;
    return IMG_STATUS_OK;
}

static int vmdk_extent_tuple_matches(
    const vmdk_descriptor* descriptor,
    uint32_t left_index,
    uint32_t right_index,
    const char* left_path,
    const char* right_path)
{
    const vmdk_extent_desc* left = &descriptor->extents[left_index];
    const vmdk_extent_desc* right = &descriptor->extents[right_index];
    uint64_t left_offset = (left->has_offset != 0) ? left->offset_sectors : 0U;
    uint64_t right_offset = (right->has_offset != 0) ? right->offset_sectors : 0U;

    return (vmdk_path_names_equal(left_path, right_path) != 0) &&
           (strcmp(left->type, right->type) == 0) &&
           (left_offset == right_offset) &&
           (left->size_sectors == right->size_sectors);
}

static img_status vmdk_disk_open_standalone(
    vmdk_disk* disk,
    const char* text,
    size_t length,
    int read_only,
    uint32_t metadata_mode,
    int* repair_needed_out)
{
    const vmdk_descriptor* descriptor = &disk->descriptor;
    int expect_sparse = 0;
    uint64_t capacity_sectors = 0U;
    uint64_t start_sector = 0U;
    uint32_t index;
    img_status status;

    status = vmdk_descriptor_parse(text, length, &disk->descriptor);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_validate_standalone_descriptor(
        descriptor,
        &expect_sparse,
        &capacity_sectors);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    disk->capacity_sectors = capacity_sectors;
    disk->size_bytes = capacity_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    disk->extents = (vmdk_extent*)calloc(
        (size_t)descriptor->extent_count,
        sizeof(vmdk_extent));
    if (disk->extents == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    disk->extent_count = descriptor->extent_count;

    for (index = 0U; index < descriptor->extent_count; ++index) {
        vmdk_extent* extent = &disk->extents[index];

        status = vmdk_path_resolve_relative(
            disk->path,
            descriptor->extents[index].filename,
            extent->path,
            sizeof(extent->path));
        if (status != IMG_STATUS_OK) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        {
            uint32_t earlier;

            for (earlier = 0U; earlier < index; ++earlier) {
                if (vmdk_extent_tuple_matches(
                        descriptor,
                        earlier,
                        index,
                        disk->extents[earlier].path,
                        extent->path) != 0) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
            }
        }
    }

    if ((metadata_mode == (uint32_t)VMDK_METADATA_MODE_SAFE_REPAIR) &&
        (expect_sparse != 0)) {
        /* Validate every extent before the first repair write so an
         * unrepatriable extent later in the split image leaves every file
         * untouched. */
        for (index = 0U; index < descriptor->extent_count; ++index) {
            const vmdk_extent_desc* desc = &descriptor->extents[index];
            vmdk_extent probe;
            int repair_needed = 0;

            memset(&probe, 0, sizeof(probe));
            status = vmdk_extent_open_sparse(
                &probe,
                disk->extents[index].path,
                desc->size_sectors,
                1,
                (uint32_t)VMDK_METADATA_MODE_CHECK,
                &repair_needed);
            vmdk_extent_release(&probe);
            if ((status != IMG_STATUS_OK) &&
                !((status == IMG_STATUS_LAYOUT_ERROR) && (repair_needed != 0))) {
                return status;
            }
        }
    }

    for (index = 0U; index < descriptor->extent_count; ++index) {
        vmdk_extent* extent = &disk->extents[index];
        const vmdk_extent_desc* desc = &descriptor->extents[index];

        extent->start_sector = start_sector;
        if (expect_sparse != 0) {
            status = vmdk_extent_open_sparse(
                extent,
                extent->path,
                desc->size_sectors,
                read_only,
                metadata_mode,
                repair_needed_out);
        } else {
            uint64_t offset_sectors =
                (desc->has_offset != 0) ? desc->offset_sectors : 0U;

            status = vmdk_extent_open_flat(
                extent,
                extent->path,
                desc->size_sectors,
                offset_sectors,
                read_only);
        }
        if (status != IMG_STATUS_OK) {
            return status;
        }
        start_sector += desc->size_sectors;
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_disk_load_monolithic(
    vmdk_disk* disk,
    FILE* stream,
    uint64_t size_bytes,
    int read_only,
    uint32_t metadata_mode,
    int* repair_needed_out)
{
    unsigned char header_raw[VMDK_HEADER_SIZE];
    vmdk_sparse_header header;
    vmdk_sparse_layout layout;
    uint64_t host_sectors;
    vmdk_extent* extent;
    vmdk_host main_host;
    img_status status;

    if ((size_bytes < (uint64_t)VMDK_HEADER_SIZE) ||
        ((size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    host_sectors = size_bytes / (uint64_t)VMDK_SECTOR_SIZE;
    memset(&main_host, 0, sizeof(main_host));
    main_host.stream = stream;
    main_host.size_bytes = size_bytes;
    main_host.read_only = read_only;
    status = vmdk_host_read_at(&main_host, 0U, header_raw, sizeof(header_raw));
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }
    vmdk_sparse_decode_header(header_raw, &header);
    status = vmdk_sparse_validate_header_features(&header);
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }

    status = vmdk_sparse_read_embedded_descriptor(
        &main_host,
        &header,
        host_sectors,
        1,
        &disk->descriptor);
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }
    status = vmdk_validate_monolithic_descriptor(
        &disk->descriptor,
        header.capacity_sectors);
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }
    status = vmdk_sparse_calculate_layout(
        header.capacity_sectors,
        (uint32_t)header.grain_size_sectors,
        header.num_gtes_per_gt,
        &layout);
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }
    if (metadata_mode != VMDK_METADATA_MODE_NONE) {
        status = vmdk_sparse_check_repair_metadata(
            &main_host,
            &header,
            &layout,
            1,
            metadata_mode,
            NULL,
            repair_needed_out);
        if (status != IMG_STATUS_OK) {
            (void)fclose(stream);
            return status;
        }
    }

    disk->extents = (vmdk_extent*)calloc(1U, sizeof(vmdk_extent));
    if (disk->extents == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    disk->extent_count = 1U;
    extent = &disk->extents[0];
    extent->is_sparse = 1;
    extent->start_sector = 0U;
    extent->size_sectors = header.capacity_sectors;
    extent->flat_offset_bytes = 0U;
    memcpy(extent->path, disk->path, strlen(disk->path) + 1U);
    extent->host.stream = stream;
    extent->host.size_bytes = size_bytes;
    extent->host.read_only = read_only;
    extent->sparse.header = header;
    extent->sparse.layout = layout;

    status = vmdk_sparse_load_metadata(
        &extent->host,
        &extent->sparse,
        host_sectors,
        1);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    disk->capacity_sectors = header.capacity_sectors;
    disk->size_bytes =
        header.capacity_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    disk->descriptor_embedded = 1;
    disk->descriptor_offset_bytes =
        header.descriptor_offset_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    disk->descriptor_size_bytes =
        header.descriptor_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    return IMG_STATUS_OK;
}

static img_status vmdk_disk_load(
    vmdk_disk* disk,
    FILE* stream,
    uint64_t size_bytes,
    int read_only,
    uint32_t metadata_mode,
    int* repair_needed_out)
{
    unsigned char prefix[VMDK_HEADER_SIZE];
    size_t prefix_length;
    vmdk_host main_host;
    img_status status;

    if (size_bytes < 4U) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    prefix_length = (size_bytes < (uint64_t)sizeof(prefix))
        ? (size_t)size_bytes
        : sizeof(prefix);
    memset(&main_host, 0, sizeof(main_host));
    main_host.stream = stream;
    main_host.size_bytes = size_bytes;
    main_host.read_only = read_only;
    status = vmdk_host_read_at(&main_host, 0U, prefix, prefix_length);
    if (status != IMG_STATUS_OK) {
        (void)fclose(stream);
        return status;
    }
    if (memcmp(prefix, "KDMV", 4U) == 0) {
        return vmdk_disk_load_monolithic(
            disk,
            stream,
            size_bytes,
            read_only,
            metadata_mode,
            repair_needed_out);
    }
    if (memcmp(prefix, "COWD", 4U) == 0) {
        (void)fclose(stream);
        return IMG_STATUS_UNSUPPORTED;
    }
    {
        unsigned char* text = NULL;
        size_t text_length = 0U;
        int looks_like;

        status = vmdk_descriptor_read_text(
            &main_host,
            size_bytes,
            &text,
            &text_length);
        (void)fclose(stream);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        looks_like = vmdk_looks_like_descriptor(text, text_length);
        if (looks_like == 0) {
            free(text);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = vmdk_disk_open_standalone(
            disk,
            (const char*)text,
            text_length,
            read_only,
            metadata_mode,
            repair_needed_out);
        free(text);
        return status;
    }
}

img_status vmdk_disk_open_stream(
    const char* path,
    FILE* stream,
    uint64_t size_bytes,
    int read_only,
    uint32_t metadata_mode,
    uint32_t depth,
    const vmdk_ancestor* ancestors,
    vmdk_disk** out_disk,
    int* repair_needed_out)
{
    vmdk_disk* disk;
    img_status status;

    if (repair_needed_out != NULL) {
        *repair_needed_out = 0;
    }
    if ((path == NULL) || (stream == NULL) || (out_disk == NULL)) {
        if (stream != NULL) {
            (void)fclose(stream);
        }
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_disk = NULL;
    disk = (vmdk_disk*)calloc(1U, sizeof(*disk));
    if (disk == NULL) {
        (void)fclose(stream);
        return IMG_STATUS_NO_MEMORY;
    }
    img_plugin_lock_init(&disk->lock);
    disk->magic = VMDK_CONTEXT_MAGIC;
    disk->read_only = read_only;
    disk->chain_depth = depth;
    if (strlen(path) >= VMDK_PATH_MAX) {
        (void)fclose(stream);
        vmdk_disk_free(disk);
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memcpy(disk->path, path, strlen(path) + 1U);

    status = vmdk_disk_load(
        disk,
        stream,
        size_bytes,
        read_only,
        metadata_mode,
        repair_needed_out);
    if (status == IMG_STATUS_OK) {
        status = vmdk_disk_resolve_parent(disk, ancestors);
    }
    if (status != IMG_STATUS_OK) {
        vmdk_disk_free(disk);
        return status;
    }
    *out_disk = disk;
    return IMG_STATUS_OK;
}

img_status vmdk_disk_open_existing(
    const char* path,
    int read_only,
    uint32_t metadata_mode,
    uint32_t depth,
    const vmdk_ancestor* ancestors,
    vmdk_disk** out_disk,
    int* repair_needed_out)
{
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    img_status status;

    if (repair_needed_out != NULL) {
        *repair_needed_out = 0;
    }
    if ((path == NULL) || (path[0] == '\0') || (out_disk == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_disk = NULL;
    status = mkfs_open_existing(path, read_only, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (mkfs_file_size(stream, &size_bytes) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    return vmdk_disk_open_stream(
        path,
        stream,
        size_bytes,
        read_only,
        metadata_mode,
        depth,
        ancestors,
        out_disk,
        repair_needed_out);
}

void vmdk_disk_free(vmdk_disk* disk)
{
    uint32_t index;

    if (disk == NULL) {
        return;
    }
    if (disk->parent != NULL) {
        vmdk_disk_free(disk->parent);
        disk->parent = NULL;
    }
    if (disk->extents != NULL) {
        for (index = 0U; index < disk->extent_count; ++index) {
            vmdk_extent_release(&disk->extents[index]);
        }
        free(disk->extents);
        disk->extents = NULL;
    }
    img_plugin_lock_destroy(&disk->lock);
    disk->magic = 0U;
    memset(disk, 0, sizeof(*disk));
    free(disk);
}

img_status vmdk_get_disk(img_instance* io, vmdk_disk** out_disk)
{
    vmdk_disk* disk;

    if ((io == NULL) || (out_disk == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    disk = (vmdk_disk*)io->context;
    if (disk->magic != VMDK_CONTEXT_MAGIC) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_disk = disk;
    return IMG_STATUS_OK;
}

img_status vmdk_disk_parent_read(
    void* user,
    uint64_t offset,
    void* data,
    size_t length)
{
    return vmdk_disk_read_internal((const vmdk_disk*)user, offset, data, length);
}

img_status vmdk_disk_extent_next(
    vmdk_extent_cursor* cursor,
    vmdk_extent** extent_out,
    uint64_t* local_offset_out,
    uint64_t* chunk_out,
    uint64_t* extent_start_out)
{
    if ((cursor == NULL) || (extent_out == NULL) ||
        (local_offset_out == NULL) || (chunk_out == NULL) ||
        (extent_start_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *extent_out = NULL;
    if (cursor->disk == NULL) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    while (cursor->remaining > 0U) {
        vmdk_extent* extent;
        uint64_t extent_start;
        uint64_t extent_bytes;
        uint64_t extent_end;
        uint64_t local_offset;
        uint64_t available;
        uint64_t chunk;

        if ((cursor->index >= cursor->disk->extent_count) ||
            (cursor->disk->extents == NULL)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        extent = &cursor->disk->extents[cursor->index];
        cursor->index += 1U;
        if ((vmdk_sectors_to_bytes(extent->size_sectors, &extent_bytes) == 0) ||
            (vmdk_sectors_to_bytes(extent->start_sector, &extent_start) == 0) ||
            (extent_start > (UINT64_MAX - extent_bytes))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        extent_end = extent_start + extent_bytes;
        if (cursor->offset >= extent_end) {
            continue;
        }
        if (cursor->offset < extent_start) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        local_offset = cursor->offset - extent_start;
        available = extent_bytes - local_offset;
        chunk = (cursor->remaining < available)
            ? cursor->remaining
            : available;
        cursor->offset += chunk;
        cursor->remaining -= chunk;
        *extent_out = extent;
        *local_offset_out = local_offset;
        *chunk_out = chunk;
        *extent_start_out = extent_start;
        return IMG_STATUS_OK;
    }
    return IMG_STATUS_OK;
}

int vmdk_disk_is_monolithic_sparse(const vmdk_disk* disk)
{
    return (disk != NULL) &&
           (disk->descriptor_embedded != 0) &&
           (disk->extent_count == 1U) &&
           (disk->extents != NULL) &&
           (disk->extents[0].is_sparse != 0) &&
           (vmdk_text_equals_ascii_ci(
                disk->descriptor.create_type,
                "monolithicSparse") != 0);
}

img_status vmdk_disk_read_internal(
    const vmdk_disk* disk,
    uint64_t offset,
    void* data,
    size_t length)
{
    img_status status;
    vmdk_extent_cursor cursor;
    unsigned char* output;

    if (disk == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > disk->size_bytes) ||
        ((uint64_t)length > (disk->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    cursor.disk = disk;
    cursor.offset = offset;
    cursor.remaining = (uint64_t)length;
    cursor.index = 0U;
    output = (unsigned char*)data;
    for (;;) {
        vmdk_extent* extent;
        uint64_t local_offset;
        uint64_t chunk;
        uint64_t extent_start;

        status = vmdk_disk_extent_next(
            &cursor,
            &extent,
            &local_offset,
            &chunk,
            &extent_start);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (extent == NULL) {
            break;
        }
        if (extent->is_sparse != 0) {
            status = vmdk_sparse_read_with_parent(
                &extent->host,
                &extent->sparse,
                local_offset,
                output,
                (size_t)chunk,
                extent_start,
                (disk->parent != NULL) ? vmdk_disk_parent_read : NULL,
                disk->parent);
        } else {
            status = vmdk_extent_read(extent, local_offset, output, (size_t)chunk);
        }
        if (status != IMG_STATUS_OK) {
            return status;
        }
        output += (size_t)chunk;
    }
    return IMG_STATUS_OK;
}

byteio_status vmdk_context_read_at(
    vmdk_disk* disk, uint64_t offset, void* data, uint64_t length)
{
    img_status status;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
#if SIZE_MAX < UINT64_MAX
    if (length > (uint64_t)SIZE_MAX) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#endif
    status = vmdk_disk_read_internal(disk, offset, data, (size_t)length);
    return img_status_to_byteio_status(status);
}

static img_status vmdk_disk_update_cid(vmdk_disk* disk)
{
    unsigned char* text = NULL;
    size_t length = 0U;
    size_t cid_offset = 0U;
    uint32_t new_cid;
    uint32_t attempts;
    img_status status;

    new_cid = vmdk_generate_cid();
    for (attempts = 0U; attempts < 8U; ++attempts) {
        if (new_cid != disk->descriptor.cid) {
            break;
        }
        new_cid = vmdk_generate_cid();
    }
    if (disk->descriptor_embedded != 0) {
        vmdk_extent* extent;

        if ((disk->extent_count == 0U) || (disk->extents == NULL)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        extent = &disk->extents[0];
        if ((disk->descriptor_size_bytes == 0U) ||
            (disk->descriptor_size_bytes > VMDK_DESCRIPTOR_MAX_BYTES) ||
            (disk->descriptor_size_bytes > (uint64_t)SIZE_MAX) ||
            (disk->descriptor_offset_bytes >
             (extent->host.size_bytes)) ||
            (disk->descriptor_size_bytes >
             (extent->host.size_bytes - disk->descriptor_offset_bytes))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        length = (size_t)disk->descriptor_size_bytes;
        text = (unsigned char*)malloc(length);
        if (text == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        status = vmdk_host_read_at(
            &extent->host,
            disk->descriptor_offset_bytes,
            text,
            length);
        if (status != IMG_STATUS_OK) {
            free(text);
            return status;
        }
        status = vmdk_descriptor_patch_cid(text, length, new_cid, &cid_offset);
        if (status != IMG_STATUS_OK) {
            free(text);
            return status;
        }
        status = vmdk_host_write_at(
            &extent->host,
            disk->descriptor_offset_bytes,
            text,
            length);
        free(text);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = vmdk_host_flush(&extent->host);
    } else {
        FILE* stream = NULL;
        uint64_t size_bytes = 0U;
        vmdk_host descriptor_host;

        stream = mkfs_file_open_utf8(disk->path, "r+b");
        if (stream == NULL) {
            return IMG_STATUS_IO_ERROR;
        }
        if (mkfs_file_size(stream, &size_bytes) != 0) {
            (void)fclose(stream);
            return IMG_STATUS_IO_ERROR;
        }
        memset(&descriptor_host, 0, sizeof(descriptor_host));
        descriptor_host.stream = stream;
        descriptor_host.size_bytes = size_bytes;
        status = vmdk_descriptor_read_text(
            &descriptor_host,
            size_bytes,
            &text,
            &length);
        if (status != IMG_STATUS_OK) {
            (void)fclose(stream);
            return status;
        }
        status = vmdk_descriptor_patch_cid(text, length, new_cid, &cid_offset);
        if (status != IMG_STATUS_OK) {
            free(text);
            (void)fclose(stream);
            return status;
        }
        if ((mkfs_file_seek(stream, 0U, SEEK_SET) != 0) ||
            (fwrite(text, 1U, length, stream) != length) ||
            (mkfs_file_sync(stream) != 0)) {
            free(text);
            (void)fclose(stream);
            return IMG_STATUS_IO_ERROR;
        }
        free(text);
        (void)fclose(stream);
        status = IMG_STATUS_OK;
    }
    if (status != IMG_STATUS_OK) {
        return status;
    }
    disk->descriptor.cid = new_cid;
    return IMG_STATUS_OK;
}

img_status vmdk_disk_note_write(vmdk_disk* disk)
{
    img_status status;

    if ((disk == NULL) || (disk->parent == NULL) || (disk->cid_updated != 0)) {
        return IMG_STATUS_OK;
    }
    status = vmdk_disk_update_cid(disk);
    if (status != IMG_STATUS_OK) {
        disk->write_broken = 1;
        return status;
    }
    disk->cid_updated = 1;
    return IMG_STATUS_OK;
}

byteio_status vmdk_context_write_at(
    vmdk_disk* disk, uint64_t offset, const void* data, uint64_t length)
{
    img_status status;
    vmdk_extent_cursor cursor;
    const unsigned char* input;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (disk->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if (disk->write_broken != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    if (data == NULL) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    if ((offset > disk->size_bytes) ||
        (length > (disk->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#if SIZE_MAX < UINT64_MAX
    if (length > (uint64_t)SIZE_MAX) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
#endif
    cursor.disk = disk;
    cursor.offset = offset;
    cursor.remaining = length;
    cursor.index = 0U;
    input = (const unsigned char*)data;
    for (;;) {
        vmdk_extent* extent;
        uint64_t local_offset;
        uint64_t chunk;
        uint64_t extent_start;

        status = vmdk_disk_extent_next(
            &cursor,
            &extent,
            &local_offset,
            &chunk,
            &extent_start);
        if (status != IMG_STATUS_OK) {
            return img_status_to_byteio_status(status);
        }
        if (extent == NULL) {
            break;
        }
        if (extent->is_sparse != 0) {
            status = vmdk_sparse_write_with_parent(
                &extent->host,
                &extent->sparse,
                local_offset,
                input,
                (size_t)chunk,
                extent_start,
                (disk->parent != NULL) ? vmdk_disk_parent_read : NULL,
                disk->parent);
        } else {
            status = vmdk_extent_write(extent, local_offset, input, (size_t)chunk);
        }
        if (status != IMG_STATUS_OK) {
            return img_status_to_byteio_status(status);
        }
        input += (size_t)chunk;
    }
    return img_status_to_byteio_status(vmdk_disk_note_write(disk));
}

byteio_status vmdk_context_fill_range(
    vmdk_disk* disk,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    img_status status;
    vmdk_extent_cursor cursor;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (disk->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    if (disk->write_broken != 0) {
        return BYTEIO_STATUS_IO_ERROR;
    }
    if ((offset > disk->size_bytes) || (length > (disk->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    cursor.disk = disk;
    cursor.offset = offset;
    cursor.remaining = length;
    cursor.index = 0U;
    for (;;) {
        vmdk_extent* extent;
        uint64_t local_offset;
        uint64_t chunk;
        uint64_t extent_start;

        status = vmdk_disk_extent_next(
            &cursor,
            &extent,
            &local_offset,
            &chunk,
            &extent_start);
        if (status != IMG_STATUS_OK) {
            return img_status_to_byteio_status(status);
        }
        if (extent == NULL) {
            break;
        }
        if (extent->is_sparse != 0) {
            status = vmdk_sparse_fill_with_parent(
                &extent->host,
                &extent->sparse,
                local_offset,
                chunk,
                value,
                extent_start,
                (disk->parent != NULL) ? vmdk_disk_parent_read : NULL,
                disk->parent);
        } else {
            status = vmdk_extent_fill(extent, local_offset, chunk, value);
        }
        if (status != IMG_STATUS_OK) {
            return img_status_to_byteio_status(status);
        }
    }
    return img_status_to_byteio_status(vmdk_disk_note_write(disk));
}

img_status vmdk_io_resize(img_instance* instance, uint64_t size_bytes)
{
    vmdk_disk* disk;
    img_status status;

    status = vmdk_get_disk(instance, &disk);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_disk_resize(disk, size_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    instance->io.size_bytes = size_bytes;
    return IMG_STATUS_OK;
}

byteio_status vmdk_context_flush(vmdk_disk* disk)
{
    img_status status;
    img_status first_error = IMG_STATUS_OK;
    uint32_t index;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    for (index = 0U; index < disk->extent_count; ++index) {
        status = vmdk_extent_flush(&disk->extents[index]);
        if ((status != IMG_STATUS_OK) && (first_error == IMG_STATUS_OK)) {
            first_error = status;
        }
    }
    return img_status_to_byteio_status(first_error);
}

void vmdk_io_close(img_instance* instance)
{
    if (instance == NULL) {
        return;
    }
    if (instance->context != NULL) {
        vmdk_disk_free((vmdk_disk*)instance->context);
    }
    memset(instance, 0, sizeof(*instance));
}

img_status vmdk_file_get_info(img_instance* io, vmdk_file_info* info)
{
    vmdk_disk* disk;
    img_status status;
    uint32_t index;
    int have_sparse = 0;
    uint64_t total_host_size = 0U;

    status = vmdk_get_disk(io, &disk);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (info == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(info, 0, sizeof(*info));
    (void)snprintf(
        info->create_type,
        sizeof(info->create_type),
        "%s",
        disk->descriptor.create_type);
    info->size_bytes = disk->size_bytes;
    info->capacity_sectors = disk->capacity_sectors;
    info->cid = disk->descriptor.cid;
    info->parent_cid = disk->descriptor.parent_cid;
    info->extent_count = disk->extent_count;
    for (index = 0U; index < disk->extent_count; ++index) {
        const vmdk_extent* extent = &disk->extents[index];

        total_host_size += extent->host.size_bytes;
        if (extent->is_sparse != 0) {
            if (have_sparse == 0) {
                have_sparse = 1;
                info->grain_size_sectors =
                    (uint32_t)extent->sparse.header.grain_size_sectors;
                info->num_gtes_per_gt = extent->sparse.header.num_gtes_per_gt;
                info->sparse_version = extent->sparse.header.version;
                info->sparse_flags = extent->sparse.header.flags;
                info->descriptor_offset_sectors =
                    extent->sparse.header.descriptor_offset_sectors;
                info->descriptor_size_sectors =
                    extent->sparse.header.descriptor_size_sectors;
                info->rgd_offset_sectors =
                    extent->sparse.header.rgd_offset_sectors;
                info->gd_offset_sectors =
                    extent->sparse.header.gd_offset_sectors;
                info->grain_offset_sectors =
                    extent->sparse.header.grain_offset_sectors;
            }
            info->grain_count += extent->sparse.layout.grain_count;
            info->gt_count += extent->sparse.layout.gt_count;
            info->allocated_grains += extent->sparse.allocated_grains;
        }
    }
    info->host_size_bytes = total_host_size;
    return IMG_STATUS_OK;
}
