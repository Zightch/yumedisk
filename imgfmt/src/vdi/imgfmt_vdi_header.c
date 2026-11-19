#include "imgfmt_vdi_internal.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static void imgfmt_vdi_write_le32(unsigned char* data, uint32_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
}

static void imgfmt_vdi_write_le64(unsigned char* data, uint64_t value)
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

static uint32_t imgfmt_vdi_read_le32(const unsigned char* data)
{
    return ((uint32_t)data[0]) |
           ((uint32_t)data[1] << 8U) |
           ((uint32_t)data[2] << 16U) |
           ((uint32_t)data[3] << 24U);
}

static uint64_t imgfmt_vdi_read_le64(const unsigned char* data)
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

int imgfmt_vdi_block_is_unallocated(uint32_t block_entry)
{
    return block_entry >= IMGFMT_VDI_BLOCK_ZERO;
}

int imgfmt_vdi_is_supported_image_type(uint32_t image_type)
{
    return (image_type == IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) ||
           (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED);
}

void imgfmt_vdi_zero_uuid(unsigned char* uuid)
{
    if (uuid != NULL) {
        memset(uuid, 0, 16U);
    }
}

int imgfmt_vdi_uuid_is_zero(const unsigned char* uuid)
{
    uint32_t index;

    if (uuid == NULL) {
        return 1;
    }
    for (index = 0U; index < 16U; ++index) {
        if (uuid[index] != 0U) {
            return 0;
        }
    }
    return 1;
}

static uint64_t imgfmt_vdi_mix_u64(uint64_t value)
{
    value ^= value >> 30U;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27U;
    value *= UINT64_C(0x94d049bb133111eb);
    value ^= value >> 31U;
    return value;
}

void imgfmt_vdi_uuid_generate(unsigned char* uuid)
{
    static uint64_t uuid_counter = 0U;
    struct timespec ts;
    uint64_t seed;
    uint64_t value0;
    uint64_t value1;
    uint32_t index;

    if (uuid == NULL) {
        return;
    }

    memset(&ts, 0, sizeof(ts));
    (void)timespec_get(&ts, TIME_UTC);
    uuid_counter += 1U;
    seed = ((uint64_t)(uint32_t)ts.tv_sec << 32U) ^
           (uint64_t)(uint32_t)ts.tv_nsec ^
           (uint64_t)(unsigned int)clock() ^
           (uint64_t)(uintptr_t)uuid ^
           uuid_counter;
    value0 = imgfmt_vdi_mix_u64(seed ^ UINT64_C(0x6a09e667f3bcc909));
    value1 = imgfmt_vdi_mix_u64((seed + UINT64_C(0x9e3779b97f4a7c15)) ^ UINT64_C(0xbb67ae8584caa73b));

    for (index = 0U; index < 8U; ++index) {
        uuid[index] = (unsigned char)((value0 >> (index * 8U)) & 0xffU);
        uuid[index + 8U] = (unsigned char)((value1 >> (index * 8U)) & 0xffU);
    }
    uuid[6] = (unsigned char)((uuid[6] & 0x0fU) | 0x40U);
    uuid[8] = (unsigned char)((uuid[8] & 0x3fU) | 0x80U);
}

void imgfmt_vdi_mark_modified(imgfmt_vdi_file_context* context)
{
    if (context == NULL) {
        return;
    }
    imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
}

static img_status imgfmt_vdi_decode_pre_header(
    const unsigned char* raw_pre_header,
    imgfmt_vdi_pre_header* pre_header)
{
    if ((raw_pre_header == NULL) || (pre_header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(pre_header, 0, sizeof(*pre_header));
    memcpy(pre_header->text, raw_pre_header, sizeof(pre_header->text));
    pre_header->signature = imgfmt_vdi_read_le32(raw_pre_header + IMGFMT_VDI_PRE_HEADER_SIGNATURE_OFFSET);
    pre_header->version = imgfmt_vdi_read_le32(raw_pre_header + IMGFMT_VDI_PRE_HEADER_VERSION_OFFSET);
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_decode_header(
    const unsigned char* raw_header,
    imgfmt_vdi_header* header)
{
    if ((raw_header == NULL) || (header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(header, 0, sizeof(*header));
    header->header_size = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_HEADER_SIZE);
    header->image_type = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_IMAGE_TYPE);
    header->image_flags = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_IMAGE_FLAGS);
    memcpy(header->description, raw_header + IMGFMT_VDI_HEADER_OFFSET_DESCRIPTION, sizeof(header->description));
    header->offset_bmap = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_OFFSET_BMAP);
    header->offset_data = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_OFFSET_DATA);
    header->cylinders = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_CYLINDERS);
    header->heads = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_HEADS);
    header->sectors = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_SECTORS);
    header->sector_size = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_SECTOR_SIZE);
    header->unused1 = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_UNUSED1);
    header->disk_size = imgfmt_vdi_read_le64(raw_header + IMGFMT_VDI_HEADER_OFFSET_DISK_SIZE);
    header->block_size = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCK_SIZE);
    header->block_extra = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCK_EXTRA);
    header->blocks_in_image = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE);
    header->blocks_allocated = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCKS_ALLOCATED);
    memcpy(header->uuid_image, raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_IMAGE, sizeof(header->uuid_image));
    memcpy(header->uuid_last_snap, raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_LAST_SNAP, sizeof(header->uuid_last_snap));
    memcpy(header->uuid_link, raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_LINK, sizeof(header->uuid_link));
    memcpy(header->uuid_parent, raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_PARENT, sizeof(header->uuid_parent));
    header->lchs_cylinders = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_CYLINDERS);
    header->lchs_heads = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_HEADS);
    header->lchs_sectors = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_SECTORS);
    header->lchs_sector_size = imgfmt_vdi_read_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_SECTOR_SIZE);
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_validate_pre_header(const imgfmt_vdi_pre_header* pre_header)
{
    if (pre_header == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (pre_header->signature != IMGFMT_VDI_SIGNATURE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (pre_header->version != IMGFMT_VDI_VERSION_UINT32) {
        return IMG_STATUS_UNSUPPORTED;
    }
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_validate_header(
    const imgfmt_vdi_header* header,
    uint64_t host_size_bytes,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes,
    uint32_t* total_block_span)
{
    uint64_t logical_span;
    uint64_t data_end;
    uint32_t expected_blocks_in_image;
    uint32_t expected_block_map_bytes;
    uint32_t expected_block_map_padded_bytes;
    uint32_t expected_offset_bmap;
    uint32_t expected_offset_data;
    uint32_t expected_total_block_span;
    img_status status;

    if ((header == NULL) ||
        (block_map_bytes == NULL) ||
        (block_map_padded_bytes == NULL) ||
        (total_block_span == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (header->header_size < IMGFMT_VDI_HEADER_SIZE_UINT32) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!imgfmt_vdi_is_supported_image_type(header->image_type)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header->sector_size != IMGFMT_VDI_SECTOR_SIZE) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((header->lchs_sector_size != 0U) &&
        (header->lchs_sector_size != IMGFMT_VDI_SECTOR_SIZE)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header->disk_size == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->blocks_allocated > header->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = imgfmt_vdi_calculate_layout(
        header->disk_size,
        header->block_size,
        header->block_extra,
        IMGFMT_VDI_DATA_ALIGNMENT,
        &expected_blocks_in_image,
        &expected_block_map_bytes,
        &expected_block_map_padded_bytes,
        &expected_offset_bmap,
        &expected_offset_data,
        &expected_total_block_span);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *block_map_bytes = expected_block_map_bytes;
    *block_map_padded_bytes = expected_block_map_padded_bytes;
    *total_block_span = expected_total_block_span;

    logical_span = (uint64_t)header->blocks_in_image * (uint64_t)header->block_size;
    if (header->disk_size > logical_span) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (expected_blocks_in_image != header->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (expected_block_map_bytes != (header->blocks_in_image * (uint32_t)sizeof(uint32_t))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (expected_total_block_span != (header->block_size + header->block_extra)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->offset_bmap < (IMGFMT_VDI_PRE_HEADER_SIZE + header->header_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header->offset_bmap % IMGFMT_VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header->offset_data % IMGFMT_VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->offset_bmap != expected_offset_bmap) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->offset_data != expected_offset_data) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((uint64_t)header->offset_bmap + (uint64_t)(*block_map_bytes) > (uint64_t)header->offset_data) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->offset_data > host_size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (header->image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) {
        data_end = (uint64_t)header->offset_data +
                   ((uint64_t)header->blocks_in_image * (uint64_t)(*total_block_span));
        if (data_end > host_size_bytes) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (header->blocks_allocated != header->blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    } else {
        data_end = (uint64_t)header->offset_data +
                   ((uint64_t)header->blocks_allocated * (uint64_t)(*total_block_span));
        if (data_end > host_size_bytes) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }

    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_load_header(img_io* host_io, imgfmt_vdi_file_context* context)
{
    unsigned char raw_pre_header[IMGFMT_VDI_PRE_HEADER_SIZE];
    unsigned char raw_header[IMGFMT_VDI_HEADER_SIZE_UINT32];
    img_status status;

    if ((host_io == NULL) || (context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host_io->size_bytes < ((uint64_t)IMGFMT_VDI_PRE_HEADER_SIZE + (uint64_t)IMGFMT_VDI_HEADER_SIZE_UINT32)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = img_io_read_at(host_io, 0U, raw_pre_header, sizeof(raw_pre_header));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_decode_pre_header(raw_pre_header, &context->pre_header);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_validate_pre_header(&context->pre_header);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = img_io_read_at(host_io, IMGFMT_VDI_PRE_HEADER_SIZE, raw_header, sizeof(raw_header));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_decode_header(raw_header, &context->header);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_validate_header(
        &context->header,
        host_io->size_bytes,
        &context->block_map_bytes,
        &context->block_map_padded_bytes,
        &context->total_block_span);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    context->data_alignment = IMGFMT_VDI_DATA_ALIGNMENT;
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_load_block_map(img_io* host_io, imgfmt_vdi_file_context* context)
{
    unsigned char* raw_block_map;
    img_status status;
    uint32_t index;

    if ((host_io == NULL) || (context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((context->block_map_bytes == 0U) || (context->block_map_padded_bytes == 0U)) {
        context->block_map = NULL;
        return IMG_STATUS_OK;
    }

    raw_block_map = (unsigned char*)calloc(1U, context->block_map_padded_bytes);
    if (raw_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    status = img_io_read_at(
        host_io,
        context->header.offset_bmap,
        raw_block_map,
        context->block_map_padded_bytes);
    if (status != IMG_STATUS_OK) {
        free(raw_block_map);
        return status;
    }

    context->block_map = (uint32_t*)calloc((size_t)context->header.blocks_in_image, sizeof(uint32_t));
    if (context->block_map == NULL) {
        free(raw_block_map);
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < context->header.blocks_in_image; ++index) {
        context->block_map[index] = imgfmt_vdi_read_le32(
            raw_block_map + ((size_t)index * sizeof(uint32_t)));
    }
    free(raw_block_map);
    return imgfmt_vdi_rebuild_allocation_state(context);
}

img_status imgfmt_vdi_store_pre_header(imgfmt_vdi_file_context* context)
{
    unsigned char raw_pre_header[IMGFMT_VDI_PRE_HEADER_SIZE];

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(raw_pre_header, 0, sizeof(raw_pre_header));
    memcpy(raw_pre_header, context->pre_header.text, sizeof(context->pre_header.text));
    imgfmt_vdi_write_le32(raw_pre_header + IMGFMT_VDI_PRE_HEADER_SIGNATURE_OFFSET, context->pre_header.signature);
    imgfmt_vdi_write_le32(raw_pre_header + IMGFMT_VDI_PRE_HEADER_VERSION_OFFSET, context->pre_header.version);
    return img_io_write_at(context->host_io, 0U, raw_pre_header, sizeof(raw_pre_header));
}

img_status imgfmt_vdi_store_header(imgfmt_vdi_file_context* context)
{
    unsigned char raw_header[IMGFMT_VDI_HEADER_SIZE_UINT32];

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(raw_header, 0, sizeof(raw_header));
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_HEADER_SIZE, context->header.header_size);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_IMAGE_TYPE, context->header.image_type);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_IMAGE_FLAGS, context->header.image_flags);
    memcpy(raw_header + IMGFMT_VDI_HEADER_OFFSET_DESCRIPTION, context->header.description, sizeof(context->header.description));
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_OFFSET_BMAP, context->header.offset_bmap);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_OFFSET_DATA, context->header.offset_data);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_CYLINDERS, context->header.cylinders);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_HEADS, context->header.heads);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_SECTORS, context->header.sectors);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_SECTOR_SIZE, context->header.sector_size);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_UNUSED1, context->header.unused1);
    imgfmt_vdi_write_le64(raw_header + IMGFMT_VDI_HEADER_OFFSET_DISK_SIZE, context->header.disk_size);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCK_SIZE, context->header.block_size);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCK_EXTRA, context->header.block_extra);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE, context->header.blocks_in_image);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_BLOCKS_ALLOCATED, context->header.blocks_allocated);
    memcpy(raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_IMAGE, context->header.uuid_image, sizeof(context->header.uuid_image));
    memcpy(raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_LAST_SNAP, context->header.uuid_last_snap, sizeof(context->header.uuid_last_snap));
    memcpy(raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_LINK, context->header.uuid_link, sizeof(context->header.uuid_link));
    memcpy(raw_header + IMGFMT_VDI_HEADER_OFFSET_UUID_PARENT, context->header.uuid_parent, sizeof(context->header.uuid_parent));
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_CYLINDERS, context->header.lchs_cylinders);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_HEADS, context->header.lchs_heads);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_SECTORS, context->header.lchs_sectors);
    imgfmt_vdi_write_le32(raw_header + IMGFMT_VDI_HEADER_OFFSET_LCHS_SECTOR_SIZE, context->header.lchs_sector_size);
    return img_io_write_at(
        context->host_io,
        IMGFMT_VDI_PRE_HEADER_SIZE,
        raw_header,
        sizeof(raw_header));
}

img_status imgfmt_vdi_store_block_map(imgfmt_vdi_file_context* context)
{
    unsigned char* raw_block_map;
    uint32_t index;
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((context->block_map == NULL) || (context->block_map_padded_bytes == 0U)) {
        return IMG_STATUS_OK;
    }

    raw_block_map = (unsigned char*)calloc(1U, context->block_map_padded_bytes);
    if (raw_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < context->header.blocks_in_image; ++index) {
        imgfmt_vdi_write_le32(
            raw_block_map + ((size_t)index * sizeof(uint32_t)),
            context->block_map[index]);
    }

    status = img_io_write_at(
        context->host_io,
        context->header.offset_bmap,
        raw_block_map,
        context->block_map_padded_bytes);
    free(raw_block_map);
    return status;
}

img_status imgfmt_vdi_sync(imgfmt_vdi_file_context* context)
{
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = imgfmt_vdi_store_pre_header(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_store_header(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_store_block_map(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return img_io_flush(context->host_io);
}
