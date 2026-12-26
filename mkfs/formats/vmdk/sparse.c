#include "internal.h"

#include <stdlib.h>
#include <string.h>

int vmdk_sectors_to_bytes(uint64_t sectors, uint64_t* bytes_out)
{
    if (sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE)) {
        return 0;
    }
    if (bytes_out != NULL) {
        *bytes_out = sectors * (uint64_t)VMDK_SECTOR_SIZE;
    }
    return 1;
}

uint32_t vmdk_read_le32(const unsigned char* data)
{
    return ((uint32_t)data[0]) |
           ((uint32_t)data[1] << 8U) |
           ((uint32_t)data[2] << 16U) |
           ((uint32_t)data[3] << 24U);
}

uint64_t vmdk_read_le64(const unsigned char* data)
{
    return ((uint64_t)data[0]) |
           ((uint64_t)data[1] << 8U) |
           ((uint64_t)data[2] << 16U) |
           ((uint64_t)data[3] << 24U) |
           ((uint64_t)data[4] << 32U) |
           ((uint64_t)data[5] << 40U) |
           ((uint64_t)data[6] << 48U) |
           ((uint64_t)data[7] << 56U);
}

static void vmdk_write_le16(unsigned char* data, uint16_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
}

void vmdk_write_le32(unsigned char* data, uint32_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
}

void vmdk_write_le64(unsigned char* data, uint64_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
    data[4] = (unsigned char)((value >> 32U) & 0xffU);
    data[5] = (unsigned char)((value >> 40U) & 0xffU);
    data[6] = (unsigned char)((value >> 48U) & 0xffU);
    data[7] = (unsigned char)((value >> 56U) & 0xffU);
}

static uint16_t vmdk_read_le16(const unsigned char* data)
{
    return (uint16_t)(((uint16_t)data[0]) | ((uint16_t)data[1] << 8U));
}

void vmdk_sparse_encode_header(
    const vmdk_sparse_header* header,
    unsigned char raw[VMDK_HEADER_SIZE])
{
    memset(raw, 0, VMDK_HEADER_SIZE);
    vmdk_write_le32(raw + VMDK_HEADER_OFFSET_MAGIC, header->magic);
    vmdk_write_le32(raw + VMDK_HEADER_OFFSET_VERSION, header->version);
    vmdk_write_le32(raw + VMDK_HEADER_OFFSET_FLAGS, header->flags);
    vmdk_write_le64(raw + VMDK_HEADER_OFFSET_CAPACITY, header->capacity_sectors);
    vmdk_write_le64(raw + VMDK_HEADER_OFFSET_GRAIN_SIZE, header->grain_size_sectors);
    vmdk_write_le64(
        raw + VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET,
        header->descriptor_offset_sectors);
    vmdk_write_le64(
        raw + VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE,
        header->descriptor_size_sectors);
    vmdk_write_le32(
        raw + VMDK_HEADER_OFFSET_NUM_GTES_PER_GT,
        header->num_gtes_per_gt);
    vmdk_write_le64(
        raw + VMDK_HEADER_OFFSET_RGD_OFFSET,
        header->rgd_offset_sectors);
    vmdk_write_le64(
        raw + VMDK_HEADER_OFFSET_GD_OFFSET,
        header->gd_offset_sectors);
    vmdk_write_le64(
        raw + VMDK_HEADER_OFFSET_OVERHEAD,
        header->grain_offset_sectors);
    raw[VMDK_HEADER_OFFSET_UNCLEAN] = header->unclean_shutdown;
    memcpy(raw + VMDK_HEADER_OFFSET_NEWLINE, header->newline, 4U);
    vmdk_write_le16(
        raw + VMDK_HEADER_OFFSET_COMPRESS_ALGORITHM,
        header->compress_algorithm);
}

void vmdk_sparse_decode_header(
    const unsigned char raw[VMDK_HEADER_SIZE],
    vmdk_sparse_header* header)
{
    memset(header, 0, sizeof(*header));
    header->magic = vmdk_read_le32(raw + VMDK_HEADER_OFFSET_MAGIC);
    header->version = vmdk_read_le32(raw + VMDK_HEADER_OFFSET_VERSION);
    header->flags = vmdk_read_le32(raw + VMDK_HEADER_OFFSET_FLAGS);
    header->capacity_sectors = vmdk_read_le64(raw + VMDK_HEADER_OFFSET_CAPACITY);
    header->grain_size_sectors = vmdk_read_le64(raw + VMDK_HEADER_OFFSET_GRAIN_SIZE);
    header->descriptor_offset_sectors =
        vmdk_read_le64(raw + VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET);
    header->descriptor_size_sectors =
        vmdk_read_le64(raw + VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE);
    header->num_gtes_per_gt =
        vmdk_read_le32(raw + VMDK_HEADER_OFFSET_NUM_GTES_PER_GT);
    header->rgd_offset_sectors =
        vmdk_read_le64(raw + VMDK_HEADER_OFFSET_RGD_OFFSET);
    header->gd_offset_sectors =
        vmdk_read_le64(raw + VMDK_HEADER_OFFSET_GD_OFFSET);
    header->grain_offset_sectors =
        vmdk_read_le64(raw + VMDK_HEADER_OFFSET_OVERHEAD);
    header->unclean_shutdown = raw[VMDK_HEADER_OFFSET_UNCLEAN];
    memcpy(header->newline, raw + VMDK_HEADER_OFFSET_NEWLINE, 4U);
    header->compress_algorithm =
        vmdk_read_le16(raw + VMDK_HEADER_OFFSET_COMPRESS_ALGORITHM);
}

static int vmdk_is_power_of_two_u64(uint64_t value)
{
    return (value != 0U) && ((value & (value - 1U)) == 0U);
}

static int vmdk_grain_size_valid(uint64_t grain_size_sectors)
{
    return vmdk_is_power_of_two_u64(grain_size_sectors) &&
           (grain_size_sectors >= VMDK_GRAIN_SIZE_MIN_SECTORS) &&
           (grain_size_sectors <= VMDK_GRAIN_SIZE_MAX_SECTORS);
}

static int vmdk_capacity_sectors_valid(uint64_t capacity_sectors)
{
    return (capacity_sectors != 0U) &&
           (vmdk_sectors_to_bytes(capacity_sectors, NULL) != 0);
}

int vmdk_sparse_zeroed_grain_enabled(const vmdk_sparse_header* header)
{
    if (header == NULL) {
        return 0;
    }
    return ((header->version >= 2U) &&
            ((header->flags & VMDK_FLAG_ZEROED_GRAIN) != 0U)) ? 1 : 0;
}

img_status vmdk_sparse_validate_header_features(const vmdk_sparse_header* header)
{
    if (header == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (header->magic != VMDK_SPARSE_MAGIC) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->version == VMDK_SPARSE_VERSION_STREAM) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((header->version < VMDK_SPARSE_VERSION_MIN) ||
        (header->version > VMDK_SPARSE_VERSION_STREAM)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header->flags & ~VMDK_FLAG_SUPPORTED) != 0U) {
        /* compressed grains, data markers and unknown flags are recognized
         * but unsupported. */
        return IMG_STATUS_UNSUPPORTED;
    }
    if (((header->flags & VMDK_FLAG_ZEROED_GRAIN) != 0U) &&
        (header->version < 2U)) {
        /* GTE=1 is only defined for sparse header version 2 and above. */
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->num_gtes_per_gt != VMDK_DEFAULT_NUM_GTES_PER_GT) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vmdk_grain_size_valid(header->grain_size_sectors) == 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vmdk_capacity_sectors_valid(header->capacity_sectors) == 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_calculate_layout(
    uint64_t capacity_sectors,
    uint32_t grain_size_sectors,
    uint32_t num_gtes_per_gt,
    vmdk_sparse_layout* layout)
{
    uint64_t grain_count;
    uint64_t gt_count;
    uint64_t gd_sectors;
    uint64_t gt_sectors;
    uint64_t gte_bytes;

    if (layout == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (vmdk_capacity_sectors_valid(capacity_sectors) == 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vmdk_grain_size_valid((uint64_t)grain_size_sectors) == 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (num_gtes_per_gt == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    grain_count = capacity_sectors / (uint64_t)grain_size_sectors;
    if ((capacity_sectors % (uint64_t)grain_size_sectors) != 0U) {
        grain_count += 1U;
    }
    if (grain_count == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_count = grain_count / (uint64_t)num_gtes_per_gt;
    if ((grain_count % (uint64_t)num_gtes_per_gt) != 0U) {
        gt_count += 1U;
    }
    if ((gt_count == 0U) ||
        (gt_count > (UINT64_MAX / (uint64_t)num_gtes_per_gt))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (gt_count > (UINT64_MAX / 4U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gd_sectors = ((gt_count * 4U) + (uint64_t)VMDK_SECTOR_SIZE - 1U) /
                 (uint64_t)VMDK_SECTOR_SIZE;
    if (gd_sectors == 0U) {
        gd_sectors = 1U;
    }
    gte_bytes = (uint64_t)num_gtes_per_gt * 4U;
    if (gte_bytes > (UINT64_MAX - (uint64_t)VMDK_SECTOR_SIZE + 1U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_sectors = (gte_bytes + (uint64_t)VMDK_SECTOR_SIZE - 1U) /
                 (uint64_t)VMDK_SECTOR_SIZE;
    if (gt_sectors == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    layout->grain_count = grain_count;
    layout->gt_count = gt_count;
    layout->gd_sectors = gd_sectors;
    layout->gt_sectors = gt_sectors;
    return IMG_STATUS_OK;
}

void vmdk_sparse_extent_release(vmdk_sparse_extent* extent)
{
    if (extent == NULL) {
        return;
    }
    free(extent->gd_entries);
    free(extent->rgd_entries);
    extent->gd_entries = NULL;
    extent->rgd_entries = NULL;
    extent->allocated_grains = 0U;
    extent->next_grain_sector = 0U;
}

static int vmdk_ranges_overlap(
    uint64_t start_a,
    uint64_t end_a,
    uint64_t start_b,
    uint64_t end_b)
{
    return (start_a < end_b) && (start_b < end_a);
}

img_status vmdk_sparse_gte_resolve(
    const vmdk_sparse_header* header,
    uint64_t host_sectors,
    uint32_t gte,
    uint64_t* grain_sector_out)
{
    uint64_t grain_sector;

    if ((header == NULL) || (grain_sector_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (gte == 0U) {
        *grain_sector_out = 0U;
        return IMG_STATUS_OK;
    }
    if (gte == 1U) {
        if (vmdk_sparse_zeroed_grain_enabled(header) == 0) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        *grain_sector_out = 0U;
        return IMG_STATUS_OK;
    }
    grain_sector = (uint64_t)gte;
    if ((header->grain_size_sectors == 0U) ||
        (grain_sector < header->grain_offset_sectors) ||
        ((grain_sector % header->grain_size_sectors) != 0U) ||
        (grain_sector > host_sectors) ||
        (header->grain_size_sectors > (host_sectors - grain_sector))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *grain_sector_out = grain_sector;
    return IMG_STATUS_OK;
}

int vmdk_sparse_gt_entry_valid(
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const vmdk_sparse_geometry* geometry,
    uint64_t host_sectors,
    uint64_t entry)
{
    uint64_t entry_end;

    if ((header == NULL) || (layout == NULL) || (geometry == NULL)) {
        return 0;
    }
    if ((entry < 1U) ||
        (entry > header->grain_offset_sectors) ||
        (layout->gt_sectors > (header->grain_offset_sectors - entry))) {
        return 0;
    }
    entry_end = entry + layout->gt_sectors;
    if (entry_end > host_sectors) {
        return 0;
    }
    if (vmdk_ranges_overlap(
            entry,
            entry_end,
            geometry->descriptor_start,
            geometry->descriptor_end) ||
        vmdk_ranges_overlap(
            entry,
            entry_end,
            geometry->gd_offset,
            geometry->gd_end) ||
        ((geometry->has_redundant != 0) &&
         vmdk_ranges_overlap(
             entry,
             entry_end,
             geometry->rgd_offset,
             geometry->rgd_end))) {
        return 0;
    }
    return 1;
}

img_status vmdk_sparse_descriptor_range(
    const vmdk_sparse_header* header,
    uint64_t host_sectors,
    uint64_t* offset_sectors_out,
    uint64_t* size_sectors_out)
{
    if ((header == NULL) || (offset_sectors_out == NULL) ||
        (size_sectors_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((header->descriptor_offset_sectors < 1U) ||
        (header->descriptor_size_sectors == 0U) ||
        (header->descriptor_size_sectors >
         (VMDK_DESCRIPTOR_MAX_BYTES / (uint64_t)VMDK_SECTOR_SIZE)) ||
        (header->descriptor_offset_sectors > host_sectors) ||
        (header->descriptor_size_sectors >
         (host_sectors - header->descriptor_offset_sectors))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *offset_sectors_out = header->descriptor_offset_sectors;
    *size_sectors_out = header->descriptor_size_sectors;
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_read_embedded_descriptor(
    const vmdk_host* host,
    const vmdk_sparse_header* header,
    uint64_t host_sectors,
    int require_zero_padding,
    vmdk_descriptor* out_descriptor)
{
    uint64_t descriptor_offset = 0U;
    uint64_t descriptor_size = 0U;
    uint64_t descriptor_bytes;
    unsigned char* raw;
    size_t text_length = 0U;
    img_status status;

    if ((host == NULL) || (header == NULL) || (out_descriptor == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vmdk_sparse_descriptor_range(
        header,
        host_sectors,
        &descriptor_offset,
        &descriptor_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    descriptor_bytes = descriptor_size * (uint64_t)VMDK_SECTOR_SIZE;
    if (descriptor_bytes > (uint64_t)SIZE_MAX) {
        return IMG_STATUS_NO_MEMORY;
    }
    raw = (unsigned char*)malloc((size_t)descriptor_bytes);
    if (raw == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    status = vmdk_host_read_at(
        host,
        descriptor_offset * (uint64_t)VMDK_SECTOR_SIZE,
        raw,
        (size_t)descriptor_bytes);
    if (status != IMG_STATUS_OK) {
        free(raw);
        return status;
    }
    while ((text_length < (size_t)descriptor_bytes) &&
           (raw[text_length] != 0U)) {
        text_length += 1U;
    }
    if (require_zero_padding != 0) {
        size_t padding_index;

        for (padding_index = text_length;
             padding_index < (size_t)descriptor_bytes;
             ++padding_index) {
            if (raw[padding_index] != 0U) {
                free(raw);
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
    }
    if (text_length == 0U) {
        free(raw);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vmdk_descriptor_parse(
        (const char*)raw,
        text_length,
        out_descriptor);
    free(raw);
    return status;
}

img_status vmdk_sparse_resolve_geometry(
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    uint64_t host_sectors,
    int has_embedded_descriptor,
    vmdk_sparse_geometry* geometry)
{
    uint64_t gd_offset;
    uint64_t gd_end;
    uint64_t rgd_offset;
    uint64_t rgd_end;
    uint64_t descriptor_offset = 0U;
    uint64_t descriptor_size = 0U;
    img_status status;

    if ((header == NULL) || (layout == NULL) || (geometry == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(geometry, 0, sizeof(*geometry));
    if (has_embedded_descriptor != 0) {
        status = vmdk_sparse_descriptor_range(
            header,
            host_sectors,
            &descriptor_offset,
            &descriptor_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        geometry->descriptor_start = descriptor_offset;
        geometry->descriptor_end = descriptor_offset + descriptor_size;
    } else {
        if ((header->descriptor_offset_sectors != 0U) ||
            (header->descriptor_size_sectors != 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if ((header->grain_offset_sectors == 0U) ||
        (header->grain_offset_sectors > host_sectors) ||
        (header->grain_offset_sectors > UINT32_MAX) ||
        (header->grain_size_sectors == 0U) ||
        ((header->grain_offset_sectors % header->grain_size_sectors) != 0U) ||
        (geometry->descriptor_end > header->grain_offset_sectors)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    gd_offset = header->gd_offset_sectors;
    if ((gd_offset < 1U) ||
        (gd_offset > header->grain_offset_sectors) ||
        (layout->gd_sectors > (header->grain_offset_sectors - gd_offset))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gd_end = gd_offset + layout->gd_sectors;
    if (vmdk_ranges_overlap(
            gd_offset,
            gd_end,
            geometry->descriptor_start,
            geometry->descriptor_end)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    geometry->gd_offset = gd_offset;
    geometry->gd_end = gd_end;

    if ((header->flags & VMDK_FLAG_REDUNDANT_GD) != 0U) {
        rgd_offset = header->rgd_offset_sectors;
        if ((rgd_offset < 1U) ||
            (rgd_offset > header->grain_offset_sectors) ||
            (layout->gd_sectors > (header->grain_offset_sectors - rgd_offset))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        rgd_end = rgd_offset + layout->gd_sectors;
        if (vmdk_ranges_overlap(
                rgd_offset,
                rgd_end,
                geometry->descriptor_start,
                geometry->descriptor_end) ||
            vmdk_ranges_overlap(rgd_offset, rgd_end, gd_offset, gd_end)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        geometry->rgd_offset = rgd_offset;
        geometry->rgd_end = rgd_end;
        geometry->has_redundant = 1;
    }
    return IMG_STATUS_OK;
}

static int vmdk_u64_compare(const void* left, const void* right)
{
    uint64_t a = *(const uint64_t*)left;
    uint64_t b = *(const uint64_t*)right;

    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

static int vmdk_u32_compare(const void* left, const void* right)
{
    uint32_t a = *(const uint32_t*)left;
    uint32_t b = *(const uint32_t*)right;

    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

typedef struct vmdk_gte_list {
    uint32_t* items;
    size_t count;
    size_t capacity;
} vmdk_gte_list;

static img_status vmdk_gte_list_append(vmdk_gte_list* list, uint32_t value)
{
    uint32_t* resized;
    size_t new_capacity;

    if (list->count == list->capacity) {
        new_capacity = (list->capacity == 0U) ? 64U : (list->capacity * 2U);
        if (new_capacity < list->capacity) {
            return IMG_STATUS_NO_MEMORY;
        }
        if (new_capacity > (SIZE_MAX / sizeof(uint32_t))) {
            return IMG_STATUS_NO_MEMORY;
        }
        resized = (uint32_t*)realloc(list->items, new_capacity * sizeof(uint32_t));
        if (resized == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        list->items = resized;
        list->capacity = new_capacity;
    }
    list->items[list->count] = value;
    list->count += 1U;
    return IMG_STATUS_OK;
}

static img_status vmdk_sparse_read_directory(
    const vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const vmdk_sparse_geometry* geometry,
    uint64_t host_sectors,
    uint64_t directory_offset,
    uint32_t** entries_out,
    uint64_t* offsets,
    size_t offsets_base)
{
    uint32_t* entries;
    unsigned char* raw;
    uint64_t raw_bytes;
    uint64_t index;
    img_status status;

    if (layout->gt_count > (uint64_t)(SIZE_MAX / sizeof(uint32_t))) {
        return IMG_STATUS_NO_MEMORY;
    }
    raw_bytes = layout->gt_count * 4U;
    if (raw_bytes > (uint64_t)SIZE_MAX) {
        return IMG_STATUS_NO_MEMORY;
    }
    entries = (uint32_t*)malloc((size_t)layout->gt_count * sizeof(uint32_t));
    if (entries == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    raw = (unsigned char*)malloc((size_t)raw_bytes);
    if (raw == NULL) {
        free(entries);
        return IMG_STATUS_NO_MEMORY;
    }
    status = vmdk_host_read_at(
        host,
        directory_offset * (uint64_t)VMDK_SECTOR_SIZE,
        raw,
        (size_t)raw_bytes);
    if (status != IMG_STATUS_OK) {
        free(raw);
        free(entries);
        return status;
    }
    for (index = 0U; index < layout->gt_count; ++index) {
        uint32_t entry = vmdk_read_le32(raw + (size_t)(index * 4U));
        uint64_t entry_offset = (uint64_t)entry;

        if (vmdk_sparse_gt_entry_valid(
                header,
                layout,
                geometry,
                host_sectors,
                entry_offset) == 0) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        entries[index] = entry;
        offsets[offsets_base + (size_t)index] = entry_offset;
    }
    free(raw);
    if (status != IMG_STATUS_OK) {
        free(entries);
        return status;
    }
    *entries_out = entries;
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_validate_gt_set(
    const vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const uint32_t* entries,
    uint64_t host_sectors,
    int* valid_out,
    uint64_t* allocated_out)
{
    uint64_t gt_bytes = layout->gt_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    uint64_t gt_count = layout->gt_count;
    uint64_t num_gtes = (uint64_t)header->num_gtes_per_gt;
    uint64_t gte_bytes = num_gtes * 4U;
    unsigned char* gt_raw;
    uint64_t gt_index;
    vmdk_gte_list allocated;
    int invalid = 0;
    img_status status = IMG_STATUS_OK;

    *valid_out = 0;
    *allocated_out = 0U;
    if ((gt_count == 0U) || (num_gtes == 0U) ||
        (gt_bytes < gte_bytes) ||
        (gt_bytes > (uint64_t)SIZE_MAX) ||
        (gt_count > (UINT64_MAX / num_gtes))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_raw = (unsigned char*)malloc((size_t)gt_bytes);
    if (gt_raw == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    memset(&allocated, 0, sizeof(allocated));

    for (gt_index = 0U; gt_index < gt_count; ++gt_index) {
        uint64_t entry_index;
        uint64_t grain_base = gt_index * num_gtes;

        status = vmdk_host_read_at(
            host,
            (uint64_t)entries[gt_index] * (uint64_t)VMDK_SECTOR_SIZE,
            gt_raw,
            (size_t)gt_bytes);
        if (status != IMG_STATUS_OK) {
            break;
        }
        for (entry_index = 0U; entry_index < num_gtes; ++entry_index) {
            uint64_t grain_index = grain_base + entry_index;
            uint32_t gte = vmdk_read_le32(gt_raw + (size_t)(entry_index * 4U));
            uint64_t grain_sector = 0U;

            if (grain_index >= layout->grain_count) {
                if (gte != 0U) {
                    invalid = 1;
                    break;
                }
                continue;
            }
            if (gte == 0U) {
                continue;
            }
            if (vmdk_sparse_gte_resolve(
                    header,
                    host_sectors,
                    gte,
                    &grain_sector) != IMG_STATUS_OK) {
                invalid = 1;
                break;
            }
            if (gte > 1U) {
                status = vmdk_gte_list_append(&allocated, gte);
                if (status != IMG_STATUS_OK) {
                    break;
                }
            }
        }
        if ((status != IMG_STATUS_OK) || (invalid != 0)) {
            break;
        }
    }
    free(gt_raw);
    if (status != IMG_STATUS_OK) {
        free(allocated.items);
        return status;
    }
    if (invalid != 0) {
        free(allocated.items);
        return IMG_STATUS_OK;
    }
    if (allocated.count > 1U) {
        size_t index;

        qsort(allocated.items, allocated.count, sizeof(uint32_t), vmdk_u32_compare);
        for (index = 1U; index < allocated.count; ++index) {
            if (allocated.items[index] == allocated.items[index - 1U]) {
                free(allocated.items);
                return IMG_STATUS_OK;
            }
        }
    }
    *valid_out = 1;
    *allocated_out = (uint64_t)allocated.count;
    free(allocated.items);
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_load_metadata(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t host_sectors,
    int has_embedded_descriptor)
{
    const vmdk_sparse_header* header;
    const vmdk_sparse_layout* layout;
    vmdk_sparse_geometry geometry;
    int has_redundant;
    uint64_t* gt_offsets = NULL;
    size_t offset_count = 0U;
    uint32_t* gd_entries = NULL;
    uint32_t* rgd_entries = NULL;
    uint64_t allocated = 0U;
    uint64_t next_grain_sector;
    int primary_valid = 0;
    img_status status;

    if ((host == NULL) || (extent == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    header = &extent->header;
    layout = &extent->layout;
    has_redundant = (header->flags & VMDK_FLAG_REDUNDANT_GD) != 0U;
    status = vmdk_sparse_resolve_geometry(
        header,
        layout,
        host_sectors,
        has_embedded_descriptor,
        &geometry);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (layout->gt_count >
        ((uint64_t)(SIZE_MAX / sizeof(uint64_t)) /
         (uint64_t)(has_redundant != 0 ? 2 : 1))) {
        return IMG_STATUS_NO_MEMORY;
    }
    offset_count = (size_t)layout->gt_count * (has_redundant != 0 ? 2U : 1U);
    if (offset_count == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_offsets = (uint64_t*)malloc(offset_count * sizeof(uint64_t));
    if (gt_offsets == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    status = vmdk_sparse_read_directory(
        host,
        header,
        layout,
        &geometry,
        host_sectors,
        geometry.gd_offset,
        &gd_entries,
        gt_offsets,
        0U);
    if (status != IMG_STATUS_OK) {
        free(gt_offsets);
        return status;
    }
    if (has_redundant != 0) {
        status = vmdk_sparse_read_directory(
            host,
            header,
            layout,
            &geometry,
            host_sectors,
            geometry.rgd_offset,
            &rgd_entries,
            gt_offsets,
            (size_t)layout->gt_count);
        if (status != IMG_STATUS_OK) {
            free(gd_entries);
            free(gt_offsets);
            return status;
        }
    }

    {
        size_t index;

        if ((has_redundant != 0) &&
            (memcmp(
                 gd_entries,
                 rgd_entries,
                 (size_t)layout->gt_count * sizeof(uint32_t)) == 0)) {
            /* A repaired primary/redundant GD pair may share the same valid GT
             * copies; identical entries are checked for self-overlap only. */
            offset_count = (size_t)layout->gt_count;
        }
        qsort(gt_offsets, offset_count, sizeof(uint64_t), vmdk_u64_compare);
        for (index = 1U; index < offset_count; ++index) {
            if (gt_offsets[index] <
                (gt_offsets[index - 1U] + layout->gt_sectors)) {
                free(gd_entries);
                free(rgd_entries);
                free(gt_offsets);
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
    }
    free(gt_offsets);
    gt_offsets = NULL;

    status = vmdk_sparse_validate_gt_set(
        host,
        header,
        layout,
        gd_entries,
        host_sectors,
        &primary_valid,
        &allocated);
    if (status != IMG_STATUS_OK) {
        free(gd_entries);
        free(rgd_entries);
        return status;
    }
    if (primary_valid == 0) {
        free(gd_entries);
        free(rgd_entries);
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (host_sectors > (UINT64_MAX - (header->grain_size_sectors - 1U))) {
        free(gd_entries);
        free(rgd_entries);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    next_grain_sector =
        ((host_sectors + header->grain_size_sectors - 1U) /
         header->grain_size_sectors) *
        header->grain_size_sectors;
    if (next_grain_sector < header->grain_offset_sectors) {
        next_grain_sector = header->grain_offset_sectors;
    }

    extent->gd_entries = gd_entries;
    extent->rgd_entries = rgd_entries;
    extent->allocated_grains = allocated;
    extent->next_grain_sector = next_grain_sector;
    return IMG_STATUS_OK;
}

static img_status vmdk_sparse_read_gte(
    const vmdk_host* host,
    const vmdk_sparse_extent* extent,
    uint64_t grain_index,
    uint32_t* gte_out)
{
    uint64_t gt_index;
    uint64_t gt_entry;
    uint64_t gt_sector;
    unsigned char raw[4];
    img_status status;

    if ((host == NULL) || (extent == NULL) || (gte_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (grain_index >= extent->layout.grain_count) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_index = grain_index / (uint64_t)extent->header.num_gtes_per_gt;
    gt_entry = grain_index % (uint64_t)extent->header.num_gtes_per_gt;
    if ((gt_index >= extent->layout.gt_count) || (extent->gd_entries == NULL)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_sector = (uint64_t)extent->gd_entries[gt_index];
    status = vmdk_host_read_at(
        host,
        (gt_sector * (uint64_t)VMDK_SECTOR_SIZE) + (gt_entry * 4U),
        raw,
        sizeof(raw));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *gte_out = vmdk_read_le32(raw);
    return IMG_STATUS_OK;
}

static img_status vmdk_sparse_write_gte(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t grain_index,
    uint32_t gte)
{
    uint64_t gt_index;
    uint64_t gt_entry;
    unsigned char raw[4];
    img_status status;

    if ((host == NULL) || (extent == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (grain_index >= extent->layout.grain_count) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_index = grain_index / (uint64_t)extent->header.num_gtes_per_gt;
    gt_entry = grain_index % (uint64_t)extent->header.num_gtes_per_gt;
    if ((gt_index >= extent->layout.gt_count) || (extent->gd_entries == NULL)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    vmdk_write_le32(raw, gte);
    status = vmdk_host_write_at(
        host,
        ((uint64_t)extent->gd_entries[gt_index] * (uint64_t)VMDK_SECTOR_SIZE) +
            (gt_entry * 4U),
        raw,
        sizeof(raw));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((extent->rgd_entries != NULL) &&
        ((extent->header.flags & VMDK_FLAG_REDUNDANT_GD) != 0U)) {
        status = vmdk_host_write_at(
            host,
            ((uint64_t)extent->rgd_entries[gt_index] * (uint64_t)VMDK_SECTOR_SIZE) +
                (gt_entry * 4U),
            raw,
            sizeof(raw));
    }
    return status;
}

static img_status vmdk_sparse_check_gte(
    const vmdk_host* host,
    const vmdk_sparse_extent* extent,
    uint32_t gte,
    uint64_t* grain_sector_out)
{
    uint64_t host_sectors;

    if (gte == 0U) {
        *grain_sector_out = 0U;
        return IMG_STATUS_OK;
    }
    if (gte == 1U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    host_sectors = host->size_bytes / (uint64_t)VMDK_SECTOR_SIZE;
    return vmdk_sparse_gte_resolve(
        &extent->header,
        host_sectors,
        gte,
        grain_sector_out);
}

static void vmdk_sparse_rollback_host(vmdk_host* host, uint64_t old_size)
{
    if (host->size_bytes > old_size) {
        (void)vmdk_host_resize(host, old_size);
    }
}

int vmdk_bytes_are_zero(const void* data, uint64_t length)
{
    const unsigned char* bytes = (const unsigned char*)data;
    uint64_t index;

    for (index = 0U; index < length; ++index) {
        if (bytes[index] != 0U) {
            return 0;
        }
    }
    return 1;
}

static img_status vmdk_sparse_store_chunk(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t grain_index,
    uint64_t in_grain,
    uint64_t chunk,
    const void* data,
    int is_fill,
    uint8_t fill_value,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user)
{
    uint32_t gte = 0U;
    uint64_t grain_sector = 0U;
    uint64_t grain_bytes;
    uint64_t grain_sectors;
    int zeroed_grain;
    int full_grain;
    int chunk_is_zero = 0;
    img_status status;

    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vmdk_sparse_read_gte(host, extent, grain_index, &gte);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    zeroed_grain = vmdk_sparse_zeroed_grain_enabled(&extent->header);
    if (gte > 1U) {
        status = vmdk_sparse_check_gte(host, extent, gte, &grain_sector);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (is_fill != 0) {
            return vmdk_host_fill_range(
                host,
                (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + in_grain,
                chunk,
                fill_value);
        }
        return vmdk_host_write_at(
            host,
            (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + in_grain,
            data,
            (size_t)chunk);
    }
    if ((gte == 1U) && (zeroed_grain == 0)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    grain_sectors = extent->header.grain_size_sectors;
    grain_bytes = grain_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    full_grain = ((in_grain == 0U) && (chunk == grain_bytes)) ? 1 : 0;

    if ((gte == 1U) ||
        ((zeroed_grain != 0) && (full_grain != 0))) {
        if (is_fill != 0) {
            chunk_is_zero = (fill_value == 0U) ? 1 : 0;
        } else {
            chunk_is_zero = vmdk_bytes_are_zero(data, chunk);
        }
    }
    if (chunk_is_zero != 0) {
        /* Explicit zero: with zeroed grain enabled a full-grain zero write
         * stores GTE=1 without allocating; writing zeros over an explicit
         * zero grain keeps GTE=1 as well. */
        return vmdk_sparse_write_gte(host, extent, grain_index, 1U);
    }

    grain_sector = extent->next_grain_sector;
    if ((grain_sector < extent->header.grain_offset_sectors) ||
        ((grain_sector % grain_sectors) != 0U) ||
        (grain_sector > UINT32_MAX) ||
        (grain_sectors > (UINT64_C(0x100000000) - grain_sector))) {
        return IMG_STATUS_UNSUPPORTED;
    }
    {
        uint64_t required_bytes = (grain_sector + grain_sectors) *
                                  (uint64_t)VMDK_SECTOR_SIZE;
        uint64_t old_host_size = host->size_bytes;

        if (required_bytes > host->size_bytes) {
            status = vmdk_host_resize(host, required_bytes);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        if (full_grain == 0) {
            if ((gte == 1U) || (parent_read == NULL)) {
                /* Either an explicit zero grain (never read the parent) or a
                 * base image: initialize the rest of the grain to zero. */
                status = vmdk_host_fill_range(
                    host,
                    grain_sector * (uint64_t)VMDK_SECTOR_SIZE,
                    grain_bytes,
                    0U);
                if (status != IMG_STATUS_OK) {
                    vmdk_sparse_rollback_host(host, old_host_size);
                    return status;
                }
            } else {
                uint64_t extent_capacity_bytes =
                    extent->header.capacity_sectors * (uint64_t)VMDK_SECTOR_SIZE;
                uint64_t grain_offset_in_extent = grain_index * grain_bytes;
                uint64_t valid_bytes = grain_bytes;
                uint64_t global_start = extent_start_bytes + grain_offset_in_extent;
                uint64_t copied = 0U;
                unsigned char copy_buffer[65536];

                if ((grain_offset_in_extent >= extent_capacity_bytes) ||
                    (valid_bytes > (extent_capacity_bytes - grain_offset_in_extent))) {
                    if (grain_offset_in_extent >= extent_capacity_bytes) {
                        vmdk_sparse_rollback_host(host, old_host_size);
                        return IMG_STATUS_LAYOUT_ERROR;
                    }
                    valid_bytes = extent_capacity_bytes - grain_offset_in_extent;
                }
                while (copied < valid_bytes) {
                    size_t piece = (valid_bytes - copied > (uint64_t)sizeof(copy_buffer))
                        ? sizeof(copy_buffer)
                        : (size_t)(valid_bytes - copied);

                    status = parent_read(
                        parent_user,
                        global_start + copied,
                        copy_buffer,
                        piece);
                    if (status != IMG_STATUS_OK) {
                        vmdk_sparse_rollback_host(host, old_host_size);
                        return status;
                    }
                    status = vmdk_host_write_at(
                        host,
                        (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + copied,
                        copy_buffer,
                        piece);
                    if (status != IMG_STATUS_OK) {
                        vmdk_sparse_rollback_host(host, old_host_size);
                        return status;
                    }
                    copied += (uint64_t)piece;
                }
                if (valid_bytes < grain_bytes) {
                    status = vmdk_host_fill_range(
                        host,
                        (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + valid_bytes,
                        grain_bytes - valid_bytes,
                        0U);
                    if (status != IMG_STATUS_OK) {
                        vmdk_sparse_rollback_host(host, old_host_size);
                        return status;
                    }
                }
            }
        }
        if (is_fill != 0) {
            status = vmdk_host_fill_range(
                host,
                (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + in_grain,
                chunk,
                fill_value);
        } else {
            status = vmdk_host_write_at(
                host,
                (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + in_grain,
                data,
                (size_t)chunk);
        }
        if (status != IMG_STATUS_OK) {
            vmdk_sparse_rollback_host(host, old_host_size);
            return status;
        }
    }
    status = vmdk_sparse_write_gte(
        host,
        extent,
        grain_index,
        (uint32_t)grain_sector);
    /* Never reuse the grain sector after a metadata write attempt: the primary
     * copy may already reference it. */
    extent->next_grain_sector = grain_sector + grain_sectors;
    extent->allocated_grains += 1U;
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_read_with_parent(
    const vmdk_host* host,
    const vmdk_sparse_extent* extent,
    uint64_t offset,
    void* data,
    size_t length,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user)
{
    uint64_t capacity_bytes;
    uint64_t grain_bytes;
    uint64_t remaining;
    uint64_t current_offset;
    unsigned char* output;

    if ((host == NULL) || (extent == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    capacity_bytes = extent->header.capacity_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    if ((offset > capacity_bytes) || ((uint64_t)length > (capacity_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    grain_bytes = extent->header.grain_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    remaining = (uint64_t)length;
    current_offset = offset;
    output = (unsigned char*)data;

    while (remaining > 0U) {
        uint64_t grain_index = current_offset / grain_bytes;
        uint64_t in_grain = current_offset % grain_bytes;
        uint64_t chunk = grain_bytes - in_grain;
        uint32_t gte = 0U;
        uint64_t grain_sector = 0U;
        img_status status;

        if (chunk > remaining) {
            chunk = remaining;
        }
        status = vmdk_sparse_read_gte(host, extent, grain_index, &gte);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (gte == 0U) {
            if (parent_read != NULL) {
                status = parent_read(
                    parent_user,
                    extent_start_bytes + current_offset,
                    output,
                    (size_t)chunk);
                if (status != IMG_STATUS_OK) {
                    return status;
                }
            } else {
                memset(output, 0, (size_t)chunk);
            }
        } else if (gte == 1U) {
            /* Explicit zero grain: reads zero even when a parent exists. */
            if (vmdk_sparse_zeroed_grain_enabled(&extent->header) == 0) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            memset(output, 0, (size_t)chunk);
        } else {
            status = vmdk_sparse_check_gte(host, extent, gte, &grain_sector);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            status = vmdk_host_read_at(
                host,
                (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + in_grain,
                output,
                (size_t)chunk);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        output += (size_t)chunk;
        current_offset += chunk;
        remaining -= chunk;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_write_with_parent(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t offset,
    const void* data,
    size_t length,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user)
{
    uint64_t capacity_bytes;
    uint64_t grain_bytes;
    uint64_t remaining;
    uint64_t current_offset;
    const unsigned char* input;

    if ((host == NULL) || (extent == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    capacity_bytes = extent->header.capacity_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    if ((offset > capacity_bytes) || ((uint64_t)length > (capacity_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (data == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    grain_bytes = extent->header.grain_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    remaining = (uint64_t)length;
    current_offset = offset;
    input = (const unsigned char*)data;

    while (remaining > 0U) {
        uint64_t grain_index = current_offset / grain_bytes;
        uint64_t in_grain = current_offset % grain_bytes;
        uint64_t chunk = grain_bytes - in_grain;
        img_status status;

        if (chunk > remaining) {
            chunk = remaining;
        }
        status = vmdk_sparse_store_chunk(
            host,
            extent,
            grain_index,
            in_grain,
            chunk,
            input,
            0,
            0U,
            extent_start_bytes,
            parent_read,
            parent_user);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        input += (size_t)chunk;
        current_offset += chunk;
        remaining -= chunk;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_fill_with_parent(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t offset,
    uint64_t length,
    uint8_t value,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user)
{
    uint64_t capacity_bytes;
    uint64_t grain_bytes;
    uint64_t remaining;
    uint64_t current_offset;

    if ((host == NULL) || (extent == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    capacity_bytes = extent->header.capacity_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    if ((offset > capacity_bytes) || (length > (capacity_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    grain_bytes = extent->header.grain_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    remaining = length;
    current_offset = offset;

    while (remaining > 0U) {
        uint64_t grain_index = current_offset / grain_bytes;
        uint64_t in_grain = current_offset % grain_bytes;
        uint64_t chunk = grain_bytes - in_grain;
        img_status status;

        if (chunk > remaining) {
            chunk = remaining;
        }
        status = vmdk_sparse_store_chunk(
            host,
            extent,
            grain_index,
            in_grain,
            chunk,
            NULL,
            1,
            value,
            extent_start_bytes,
            parent_read,
            parent_user);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        current_offset += chunk;
        remaining -= chunk;
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_sparse_discard_chunk(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t grain_index,
    uint64_t in_grain,
    uint64_t chunk,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user)
{
    uint32_t gte = 0U;
    uint64_t grain_sector = 0U;
    uint64_t grain_bytes;
    int zeroed_grain;
    int full_grain;
    img_status status;

    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vmdk_sparse_read_gte(host, extent, grain_index, &gte);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    zeroed_grain = vmdk_sparse_zeroed_grain_enabled(&extent->header);
    if ((gte == 1U) && (zeroed_grain == 0)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    grain_bytes = extent->header.grain_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    full_grain = ((in_grain == 0U) && (chunk == grain_bytes)) ? 1 : 0;

    if ((full_grain != 0) && (parent_read == NULL)) {
        /* Base image: a complete grain discard releases the logical
         * allocation to GTE=0, which always reads zero. */
        if (gte == 0U) {
            return IMG_STATUS_OK;
        }
        if (gte > 1U) {
            status = vmdk_sparse_check_gte(host, extent, gte, &grain_sector);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        status = vmdk_sparse_write_gte(host, extent, grain_index, 0U);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if ((gte > 1U) && (extent->allocated_grains > 0U)) {
            extent->allocated_grains -= 1U;
        }
        return IMG_STATUS_OK;
    }
    if (gte == 1U) {
        /* Explicit zero grain reads zero everywhere; discard is a no-op. */
        return IMG_STATUS_OK;
    }
    if (gte == 0U) {
        if (parent_read == NULL) {
            /* Unallocated base grain already reads zero: do not allocate. */
            return IMG_STATUS_OK;
        }
        /* Child image: a full-grain discard becomes GTE=1 when zeroed_grain
         * is enabled, otherwise a zero-initialized grain; a partial discard
         * first copies the parent grain and then zeroes the discarded range.
         * Both reuse the normal write/COW path. */
        return vmdk_sparse_store_chunk(
            host,
            extent,
            grain_index,
            in_grain,
            chunk,
            NULL,
            1,
            0U,
            extent_start_bytes,
            parent_read,
            parent_user);
    }
    status = vmdk_sparse_check_gte(host, extent, gte, &grain_sector);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((full_grain != 0) && (parent_read != NULL) && (zeroed_grain != 0)) {
        /* Child zeroed_grain: release the allocation to an explicit zero
         * grain so the discard never falls back to the parent. */
        status = vmdk_sparse_write_gte(host, extent, grain_index, 1U);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (extent->allocated_grains > 0U) {
            extent->allocated_grains -= 1U;
        }
        return IMG_STATUS_OK;
    }
    /* Zero in place: base/child allocated full grain (non-zeroed child keeps
     * a definite zero grain instead of GTE=0) or any partial discard. */
    return vmdk_host_fill_range(
        host,
        (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + in_grain,
        chunk,
        0U);
}

img_status vmdk_sparse_discard_with_parent(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t offset,
    uint64_t length,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user)
{
    uint64_t capacity_bytes;
    uint64_t grain_bytes;
    uint64_t remaining;
    uint64_t current_offset;

    if ((host == NULL) || (extent == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    capacity_bytes =
        extent->header.capacity_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    if ((offset > capacity_bytes) ||
        (length > (capacity_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (host->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    grain_bytes = extent->header.grain_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    remaining = length;
    current_offset = offset;

    while (remaining > 0U) {
        uint64_t grain_index = current_offset / grain_bytes;
        uint64_t in_grain = current_offset % grain_bytes;
        uint64_t chunk = grain_bytes - in_grain;
        img_status status;

        if (chunk > remaining) {
            chunk = remaining;
        }
        status = vmdk_sparse_discard_chunk(
            host,
            extent,
            grain_index,
            in_grain,
            chunk,
            extent_start_bytes,
            parent_read,
            parent_user);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        current_offset += chunk;
        remaining -= chunk;
    }
    return IMG_STATUS_OK;
}
