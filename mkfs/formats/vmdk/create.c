#include "internal.h"

#include <stdlib.h>
#include <string.h>

static void vmdk_store_le32(unsigned char* data, uint32_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
}

static int vmdk_has_suffix_ascii_ci(
    const char* text,
    size_t length,
    const char* suffix)
{
    size_t suffix_length = strlen(suffix);
    size_t index;

    if (suffix_length > length) {
        return 0;
    }
    text += length - suffix_length;
    for (index = 0U; index < suffix_length; ++index) {
        char left = text[index];
        char right = suffix[index];

        if ((left >= 'A') && (left <= 'Z')) {
            left = (char)(left + ('a' - 'A'));
        }
        if ((right >= 'A') && (right <= 'Z')) {
            right = (char)(right + ('a' - 'A'));
        }
        if (left != right) {
            return 0;
        }
    }
    return 1;
}

static img_status vmdk_sparse_plan_extent(
    vmdk_create_extent* extent,
    uint64_t capacity_sectors,
    int embedded_descriptor,
    uint32_t zeroed_grain)
{
    vmdk_sparse_header* header;
    vmdk_sparse_layout* layout;
    uint64_t metadata_start;
    uint64_t rgd_offset;
    uint64_t rgt_offset;
    uint64_t gd_offset;
    uint64_t gt_offset;
    uint64_t gt_area_sectors;
    uint64_t metadata_end;
    uint64_t grain_offset;
    uint64_t index;
    uint32_t* gd_entries = NULL;
    uint32_t* rgd_entries = NULL;
    img_status status;

    if ((extent == NULL) || (capacity_sectors == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (capacity_sectors > UINT32_MAX) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    header = &extent->sparse_header;
    layout = &extent->sparse_layout;
    memset(header, 0, sizeof(*header));
    memset(layout, 0, sizeof(*layout));

    status = vmdk_sparse_calculate_layout(
        capacity_sectors,
        VMDK_DEFAULT_GRAIN_SIZE_SECTORS,
        VMDK_DEFAULT_NUM_GTES_PER_GT,
        layout);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    metadata_start = (embedded_descriptor != 0)
        ? (VMDK_DESCRIPTOR_OFFSET_SECTORS + VMDK_DESCRIPTOR_SIZE_SECTORS)
        : UINT64_C(1);
    rgd_offset = metadata_start;
    if (layout->gd_sectors > (UINT64_MAX - rgd_offset)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    rgt_offset = rgd_offset + layout->gd_sectors;
    if (layout->gt_count > (UINT64_MAX / layout->gt_sectors)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_area_sectors = layout->gt_count * layout->gt_sectors;
    if (gt_area_sectors > (UINT64_MAX - rgt_offset)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gd_offset = rgt_offset + gt_area_sectors;
    if (layout->gd_sectors > (UINT64_MAX - gd_offset)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_offset = gd_offset + layout->gd_sectors;
    if (gt_area_sectors > (UINT64_MAX - gt_offset)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    metadata_end = gt_offset + gt_area_sectors;
    if ((metadata_end > UINT32_MAX) ||
        (metadata_end >
         (UINT32_MAX - (uint64_t)(VMDK_DEFAULT_GRAIN_SIZE_SECTORS - 1U)))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    grain_offset =
        ((metadata_end + (uint64_t)VMDK_DEFAULT_GRAIN_SIZE_SECTORS - 1U) /
         (uint64_t)VMDK_DEFAULT_GRAIN_SIZE_SECTORS) *
        (uint64_t)VMDK_DEFAULT_GRAIN_SIZE_SECTORS;
    if ((grain_offset == 0U) || (grain_offset > UINT32_MAX) ||
        (rgt_offset > UINT32_MAX) || (gt_offset > UINT32_MAX)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (layout->gt_count > ((uint64_t)SIZE_MAX / sizeof(uint32_t))) {
        return IMG_STATUS_NO_MEMORY;
    }
    gd_entries = (uint32_t*)malloc(
        (size_t)layout->gt_count * sizeof(uint32_t));
    rgd_entries = (uint32_t*)malloc(
        (size_t)layout->gt_count * sizeof(uint32_t));
    if ((gd_entries == NULL) || (rgd_entries == NULL)) {
        free(gd_entries);
        free(rgd_entries);
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < layout->gt_count; ++index) {
        uint64_t primary_gt = gt_offset + (index * layout->gt_sectors);
        uint64_t redundant_gt = rgt_offset + (index * layout->gt_sectors);

        if ((primary_gt > UINT32_MAX) || (redundant_gt > UINT32_MAX)) {
            free(gd_entries);
            free(rgd_entries);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        gd_entries[index] = (uint32_t)primary_gt;
        rgd_entries[index] = (uint32_t)redundant_gt;
    }

    header->magic = VMDK_SPARSE_MAGIC;
    header->version = (zeroed_grain != 0U) ? 2U : 1U;
    header->flags = VMDK_FLAG_NEWLINE_DETECT | VMDK_FLAG_REDUNDANT_GD;
    if (zeroed_grain != 0U) {
        header->flags |= VMDK_FLAG_ZEROED_GRAIN;
    }
    header->capacity_sectors = capacity_sectors;
    header->grain_size_sectors = (uint64_t)VMDK_DEFAULT_GRAIN_SIZE_SECTORS;
    header->descriptor_offset_sectors =
        (embedded_descriptor != 0) ? VMDK_DESCRIPTOR_OFFSET_SECTORS : 0U;
    header->descriptor_size_sectors =
        (embedded_descriptor != 0) ? VMDK_DESCRIPTOR_SIZE_SECTORS : 0U;
    header->num_gtes_per_gt = VMDK_DEFAULT_NUM_GTES_PER_GT;
    header->rgd_offset_sectors = rgd_offset;
    header->gd_offset_sectors = gd_offset;
    header->grain_offset_sectors = grain_offset;
    header->unclean_shutdown = 0U;
    header->newline[0] = 0x0aU;
    header->newline[1] = 0x20U;
    header->newline[2] = 0x0dU;
    header->newline[3] = 0x0aU;
    header->compress_algorithm = 0U;

    extent->gd_entries = gd_entries;
    extent->rgd_entries = rgd_entries;
    return IMG_STATUS_OK;
}

static void vmdk_descriptor_fill_defaults(
    vmdk_descriptor* descriptor,
    uint64_t capacity_sectors)
{
    vmdk_descriptor_init(descriptor);
    descriptor->version = 1U;
    descriptor->cid = vmdk_generate_cid();
    descriptor->parent_cid = VMDK_CID_NO_PARENT;
    descriptor->ddb.has_virtual_hw_version = 1;
    descriptor->ddb.virtual_hw_version = 4U;
    descriptor->ddb.has_adapter_type = 1;
    memcpy(descriptor->ddb.adapter_type, "ide", 4U);
    descriptor->ddb.has_heads = 1;
    descriptor->ddb.heads = 16U;
    descriptor->ddb.has_sectors = 1;
    descriptor->ddb.sectors = 63U;
    descriptor->ddb.has_cylinders = 1;
    descriptor->ddb.cylinders = capacity_sectors / (16U * 63U);
    if (descriptor->ddb.cylinders == 0U) {
        descriptor->ddb.cylinders = 1U;
    }
    descriptor->ddb.has_tools_version = 1;
    descriptor->ddb.tools_version = 2147483647U;
    descriptor->ddb.has_uuid_image = 1;
    vmdk_generate_uuid(descriptor->ddb.uuid_image);
    descriptor->ddb.has_uuid_parent = 1;
    memset(descriptor->ddb.uuid_parent, 0, sizeof(descriptor->ddb.uuid_parent));
    descriptor->ddb.has_uuid_modification = 1;
    memset(
        descriptor->ddb.uuid_modification,
        0,
        sizeof(descriptor->ddb.uuid_modification));
    descriptor->ddb.has_uuid_parentmodification = 1;
    memset(
        descriptor->ddb.uuid_parentmodification,
        0,
        sizeof(descriptor->ddb.uuid_parentmodification));
}

static img_status vmdk_create_filename_for_extent(
    const char* stem,
    uint32_t subformat,
    uint32_t index,
    char* out,
    size_t out_capacity)
{
    int written;

    if (subformat == VMDK_SUBFORMAT_MONOLITHIC_FLAT) {
        written = snprintf(out, out_capacity, "%s-flat.vmdk", stem);
    } else if (subformat == VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE) {
        written = snprintf(out, out_capacity, "%s-s%03u.vmdk", stem, (unsigned)index);
    } else {
        written = snprintf(out, out_capacity, "%s-f%03u.vmdk", stem, (unsigned)index);
    }
    if ((written < 0) || ((size_t)written >= out_capacity)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_create_plan_init(
    vmdk_create_plan* plan,
    const char* path,
    uint64_t create_size_bytes,
    uint32_t subformat,
    uint32_t zeroed_grain,
    uint64_t split_size_bytes)
{
    uint64_t capacity_sectors;
    uint64_t split_sectors;
    uint64_t extent_max_sectors;
    uint64_t remaining;
    uint64_t logical_start = 0U;
    uint32_t extent_count = 0U;
    uint32_t index;
    char basename[VMDK_EXTENT_FILENAME_MAX];
    char stem[VMDK_EXTENT_FILENAME_MAX];
    size_t stem_length;
    img_status status;

    if (plan == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(plan, 0, sizeof(*plan));
    if ((path == NULL) || (path[0] == '\0')) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((create_size_bytes == 0U) ||
        ((create_size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    capacity_sectors = create_size_bytes / (uint64_t)VMDK_SECTOR_SIZE;
    if ((capacity_sectors == 0U) ||
        (capacity_sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (strlen(path) >= VMDK_PATH_MAX) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((subformat != VMDK_SUBFORMAT_MONOLITHIC_SPARSE) &&
        (subformat != VMDK_SUBFORMAT_MONOLITHIC_FLAT) &&
        (subformat != VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE) &&
        (subformat != VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (zeroed_grain > 1U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((zeroed_grain != 0U) &&
        ((subformat == VMDK_SUBFORMAT_MONOLITHIC_FLAT) ||
         (subformat == VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (split_size_bytes == 0U) {
        split_size_bytes = VMDK_DEFAULT_SPLIT_BYTES;
    }
    if ((split_size_bytes == 0U) ||
        ((split_size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    split_sectors = split_size_bytes / (uint64_t)VMDK_SECTOR_SIZE;
    if (split_sectors == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = vmdk_path_extract_basename(path, basename, sizeof(basename));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    stem_length = strlen(basename);
    if (vmdk_has_suffix_ascii_ci(basename, stem_length, ".vmdk") != 0) {
        if (stem_length <= 5U) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        stem_length -= 5U;
    }
    if ((stem_length == 0U) || (stem_length >= sizeof(stem))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memcpy(stem, basename, stem_length);
    stem[stem_length] = '\0';

    if (subformat == VMDK_SUBFORMAT_MONOLITHIC_SPARSE) {
        extent_count = 1U;
        extent_max_sectors = capacity_sectors;
    } else if (subformat == VMDK_SUBFORMAT_MONOLITHIC_FLAT) {
        extent_count = 1U;
        extent_max_sectors = capacity_sectors;
    } else {
        uint64_t count64;

        extent_max_sectors = split_sectors;
        count64 = capacity_sectors / extent_max_sectors;
        if ((capacity_sectors % extent_max_sectors) != 0U) {
            count64 += 1U;
        }
        if ((count64 == 0U) || (count64 > VMDK_MAX_EXTENTS)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        extent_count = (uint32_t)count64;
    }

    plan->descriptor_text = (char*)malloc((size_t)VMDK_DESCRIPTOR_MAX_BYTES);
    if (plan->descriptor_text == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    memcpy(plan->main_path, path, strlen(path) + 1U);
    plan->standalone_descriptor =
        (subformat != VMDK_SUBFORMAT_MONOLITHIC_SPARSE) ? 1 : 0;
    plan->capacity_sectors = capacity_sectors;
    plan->size_bytes = create_size_bytes;

    vmdk_descriptor_fill_defaults(&plan->descriptor, capacity_sectors);
    if (subformat == VMDK_SUBFORMAT_MONOLITHIC_SPARSE) {
        memcpy(plan->descriptor.create_type, "monolithicSparse", 17U);
    } else if (subformat == VMDK_SUBFORMAT_MONOLITHIC_FLAT) {
        memcpy(plan->descriptor.create_type, "monolithicFlat", 15U);
    } else if (subformat == VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE) {
        memcpy(plan->descriptor.create_type, "twoGbMaxExtentSparse", 21U);
    } else {
        memcpy(plan->descriptor.create_type, "twoGbMaxExtentFlat", 19U);
    }
    plan->descriptor.extent_count = extent_count;

    remaining = capacity_sectors;
    for (index = 0U; index < extent_count; ++index) {
        vmdk_create_extent* extent = &plan->extents[index];
        vmdk_extent_desc* desc = &plan->descriptor.extents[index];
        uint64_t size_sectors = (remaining > extent_max_sectors)
            ? extent_max_sectors
            : remaining;
        int is_sparse = (subformat == VMDK_SUBFORMAT_MONOLITHIC_SPARSE) ||
                        (subformat == VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE);
        char filename[VMDK_EXTENT_FILENAME_MAX];

        extent->is_sparse = is_sparse;
        extent->size_sectors = size_sectors;
        if (subformat == VMDK_SUBFORMAT_MONOLITHIC_SPARSE) {
            memcpy(filename, basename, strlen(basename) + 1U);
            memcpy(extent->path, path, strlen(path) + 1U);
        } else {
            status = vmdk_create_filename_for_extent(
                stem,
                subformat,
                index + 1U,
                filename,
                sizeof(filename));
            if (status != IMG_STATUS_OK) {
                vmdk_create_plan_free(plan);
                return status;
            }
            status = vmdk_path_join_directory(
                path,
                filename,
                extent->path,
                sizeof(extent->path));
            if (status != IMG_STATUS_OK) {
                vmdk_create_plan_free(plan);
                return status;
            }
        }
        if (is_sparse != 0) {
            status = vmdk_sparse_plan_extent(
                extent,
                size_sectors,
                (subformat == VMDK_SUBFORMAT_MONOLITHIC_SPARSE) ? 1 : 0,
                zeroed_grain);
            if (status != IMG_STATUS_OK) {
                vmdk_create_plan_free(plan);
                return status;
            }
        }

        desc->access = VMDK_ACCESS_RW;
        desc->size_sectors = size_sectors;
        if (is_sparse != 0) {
            memcpy(desc->type, "SPARSE", 7U);
            desc->has_offset = 0;
        } else {
            memcpy(desc->type, "FLAT", 5U);
            desc->has_offset = 1;
            desc->offset_sectors = 0U;
        }
        memcpy(desc->filename, filename, strlen(filename) + 1U);
        logical_start += size_sectors;
        remaining -= size_sectors;
        plan->extent_count = index + 1U;
    }
    if ((remaining != 0U) || (logical_start != capacity_sectors)) {
        vmdk_create_plan_free(plan);
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = vmdk_descriptor_generate(
        &plan->descriptor,
        plan->descriptor_text,
        (size_t)VMDK_DESCRIPTOR_MAX_BYTES,
        &plan->descriptor_text_length);
    if (status != IMG_STATUS_OK) {
        vmdk_create_plan_free(plan);
        return status;
    }
    if (subformat == VMDK_SUBFORMAT_MONOLITHIC_SPARSE) {
        if (plan->descriptor_text_length >
            (size_t)(VMDK_DESCRIPTOR_SIZE_SECTORS * (uint64_t)VMDK_SECTOR_SIZE)) {
            vmdk_create_plan_free(plan);
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    }
    return IMG_STATUS_OK;
}

img_status vmdk_create_plan_set_parent(
    vmdk_create_plan* plan,
    const vmdk_descriptor* parent_descriptor,
    uint32_t link_type,
    const char* parent_hint)
{
    img_status status;

    if ((plan == NULL) || (parent_descriptor == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (plan->standalone_descriptor != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((link_type != VMDK_PARENT_LINK_QEMU_VMWARE) &&
        (link_type != VMDK_PARENT_LINK_VIRTUALBOX)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (link_type == VMDK_PARENT_LINK_QEMU_VMWARE) {
        if ((parent_hint == NULL) || (parent_hint[0] == '\0')) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (strlen(parent_hint) >=
            sizeof(plan->descriptor.parent_file_name_hint)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        plan->descriptor.parent_cid = parent_descriptor->cid;
        plan->descriptor.has_parent_file_hint = 1;
        memcpy(
            plan->descriptor.parent_file_name_hint,
            parent_hint,
            strlen(parent_hint) + 1U);
    } else {
        plan->descriptor.parent_cid = VMDK_CID_NO_PARENT;
        plan->descriptor.has_parent_file_hint = 0;
        plan->descriptor.parent_file_name_hint[0] = '\0';
    }
    plan->descriptor.ddb.has_uuid_parent = 1;
    if ((parent_descriptor->ddb.has_uuid_image != 0) &&
        (vmdk_uuid_is_zero(parent_descriptor->ddb.uuid_image) == 0)) {
        memcpy(
            plan->descriptor.ddb.uuid_parent,
            parent_descriptor->ddb.uuid_image,
            16U);
    } else {
        memset(plan->descriptor.ddb.uuid_parent, 0, 16U);
    }
    plan->descriptor.ddb.has_uuid_parentmodification = 1;
    if ((parent_descriptor->ddb.has_uuid_modification != 0) &&
        (vmdk_uuid_is_zero(parent_descriptor->ddb.uuid_modification) == 0)) {
        memcpy(
            plan->descriptor.ddb.uuid_parentmodification,
            parent_descriptor->ddb.uuid_modification,
            16U);
    } else {
        memset(plan->descriptor.ddb.uuid_parentmodification, 0, 16U);
    }
    status = vmdk_descriptor_generate(
        &plan->descriptor,
        plan->descriptor_text,
        (size_t)VMDK_DESCRIPTOR_MAX_BYTES,
        &plan->descriptor_text_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (plan->descriptor_text_length >
        (size_t)(VMDK_DESCRIPTOR_SIZE_SECTORS * (uint64_t)VMDK_SECTOR_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

void vmdk_create_plan_free(vmdk_create_plan* plan)
{
    uint32_t index;

    if (plan == NULL) {
        return;
    }
    for (index = 0U; index < VMDK_MAX_EXTENTS; ++index) {
        free(plan->extents[index].gd_entries);
        free(plan->extents[index].rgd_entries);
    }
    free(plan->descriptor_text);
    memset(plan, 0, sizeof(*plan));
}

img_status vmdk_create_write_sparse_initial(
    vmdk_host* host,
    const vmdk_sparse_extent* extent,
    const char* descriptor_text,
    size_t descriptor_length,
    int embed_descriptor)
{
    unsigned char header_raw[VMDK_HEADER_SIZE];
    unsigned char* buffer = NULL;
    uint64_t initial_size;
    uint64_t descriptor_bytes = 0U;
    uint64_t gd_bytes;
    uint32_t index;
    img_status status;

    if ((host == NULL) || (host->stream == NULL) || (extent == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (embed_descriptor != 0) {
        uint64_t max_descriptor_bytes =
            VMDK_DESCRIPTOR_MAX_BYTES;
        if ((extent->header.descriptor_offset_sectors < 1U) ||
            (extent->header.descriptor_size_sectors == 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        descriptor_bytes =
            extent->header.descriptor_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
        if ((descriptor_bytes > max_descriptor_bytes) ||
            (descriptor_text == NULL) ||
            (descriptor_length > descriptor_bytes)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    } else {
        if ((extent->header.descriptor_offset_sectors != 0U) ||
            (extent->header.descriptor_size_sectors != 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if (extent->header.grain_offset_sectors == 0U ||
        (extent->header.grain_offset_sectors >
         (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    initial_size =
        extent->header.grain_offset_sectors * (uint64_t)VMDK_SECTOR_SIZE;

    status = vmdk_host_resize(host, initial_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    vmdk_sparse_encode_header(&extent->header, header_raw);
    status = vmdk_host_write_at(host, 0U, header_raw, sizeof(header_raw));
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (embed_descriptor != 0) {
        buffer = (unsigned char*)calloc(1U, (size_t)descriptor_bytes);
        if (buffer == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        memcpy(buffer, descriptor_text, descriptor_length);
        status = vmdk_host_write_at(
            host,
            extent->header.descriptor_offset_sectors *
                (uint64_t)VMDK_SECTOR_SIZE,
            buffer,
            (size_t)descriptor_bytes);
        free(buffer);
        buffer = NULL;
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }

    gd_bytes = extent->layout.gd_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    if ((gd_bytes > (uint64_t)SIZE_MAX) ||
        (extent->layout.gt_count > (UINT64_MAX / 4U)) ||
        ((extent->layout.gt_count * 4U) > gd_bytes)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    buffer = (unsigned char*)calloc(1U, (size_t)gd_bytes);
    if (buffer == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < (uint32_t)extent->layout.gt_count; ++index) {
        vmdk_store_le32(
            buffer + ((size_t)index * 4U),
            extent->gd_entries[index]);
    }
    status = vmdk_host_write_at(
        host,
        extent->header.gd_offset_sectors * (uint64_t)VMDK_SECTOR_SIZE,
        buffer,
        (size_t)gd_bytes);
    if (status == IMG_STATUS_OK) {
        memset(buffer, 0, (size_t)gd_bytes);
        for (index = 0U; index < (uint32_t)extent->layout.gt_count; ++index) {
            vmdk_store_le32(
                buffer + ((size_t)index * 4U),
                extent->rgd_entries[index]);
        }
        status = vmdk_host_write_at(
            host,
            extent->header.rgd_offset_sectors * (uint64_t)VMDK_SECTOR_SIZE,
            buffer,
            (size_t)gd_bytes);
    }
    free(buffer);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vmdk_host_flush(host);
}

img_status vmdk_create_write_flat_initial(
    vmdk_host* host,
    uint64_t size_bytes)
{
    img_status status;

    if ((host == NULL) || (host->stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((size_bytes == 0U) ||
        ((size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vmdk_host_resize(host, size_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vmdk_host_flush(host);
}
