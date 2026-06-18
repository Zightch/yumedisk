#include "imgfmt/imgfmt_vdi.h"

#include <stdlib.h>
#include <string.h>

#define IMGFMT_VDI_SIGNATURE UINT32_C(0xbeda107f)
#define IMGFMT_VDI_SECTOR_SIZE UINT32_C(512)
#define IMGFMT_VDI_DEFAULT_BLOCK_SIZE UINT32_C(1048576)

#define IMGFMT_VDI_BLOCK_FREE UINT32_C(0xffffffff)
#define IMGFMT_VDI_BLOCK_ZERO UINT32_C(0xfffffffe)

#define IMGFMT_VDI_IMAGE_TYPE_DYNAMIC UINT32_C(1)

typedef struct imgfmt_vdi_header {
    char text[64];
    uint32_t signature;
    uint32_t version;
    uint32_t header_size;
    uint32_t image_type;
    uint32_t image_flags;
    char description[256];
    uint32_t offset_bmap;
    uint32_t offset_data;
    uint32_t cylinders;
    uint32_t heads;
    uint32_t sectors;
    uint32_t sector_size;
    uint32_t unused1;
    uint64_t disk_size;
    uint32_t block_size;
    uint32_t block_extra;
    uint32_t blocks_in_image;
    uint32_t blocks_allocated;
    unsigned char uuid_image[16];
    unsigned char uuid_last_snap[16];
    unsigned char uuid_link[16];
    unsigned char uuid_parent[16];
    uint64_t unused2[7];
} imgfmt_vdi_header;

typedef struct imgfmt_vdi_file_context {
    img_io* host_io;
    imgfmt_vdi_header header;
    uint32_t* block_map;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
} imgfmt_vdi_file_context;

static int imgfmt_vdi_block_is_unallocated(uint32_t block_entry)
{
    return block_entry >= IMGFMT_VDI_BLOCK_ZERO;
}

static img_status imgfmt_vdi_resolve_block_read(
    const imgfmt_vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t* block_entry,
    uint64_t* host_offset)
{
    uint32_t entry;

    if ((context == NULL) || (block_entry == NULL) || (host_offset == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_index >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    entry = context->block_map[block_index];
    *block_entry = entry;
    if (imgfmt_vdi_block_is_unallocated(entry)) {
        *host_offset = 0U;
        return IMG_STATUS_OK;
    }
    if (entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *host_offset = (uint64_t)context->header.offset_data +
                   ((uint64_t)entry * (uint64_t)context->header.block_size) +
                   (uint64_t)context->header.block_extra +
                   (uint64_t)offset_in_block;
    return IMG_STATUS_OK;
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

static uint32_t imgfmt_vdi_round_up_u32(uint32_t value, uint32_t alignment)
{
    uint32_t remainder;

    if (alignment == 0U) {
        return value;
    }
    remainder = value % alignment;
    if (remainder == 0U) {
        return value;
    }
    return value + (alignment - remainder);
}

static img_status imgfmt_vdi_decode_header(const unsigned char* raw_header, imgfmt_vdi_header* header)
{
    if ((raw_header == NULL) || (header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(header, 0, sizeof(*header));
    memcpy(header->text, raw_header, sizeof(header->text));
    header->signature = imgfmt_vdi_read_le32(raw_header + 64U);
    header->version = imgfmt_vdi_read_le32(raw_header + 68U);
    header->header_size = imgfmt_vdi_read_le32(raw_header + 72U);
    header->image_type = imgfmt_vdi_read_le32(raw_header + 76U);
    header->image_flags = imgfmt_vdi_read_le32(raw_header + 80U);
    memcpy(header->description, raw_header + 84U, sizeof(header->description));
    header->offset_bmap = imgfmt_vdi_read_le32(raw_header + 340U);
    header->offset_data = imgfmt_vdi_read_le32(raw_header + 344U);
    header->cylinders = imgfmt_vdi_read_le32(raw_header + 348U);
    header->heads = imgfmt_vdi_read_le32(raw_header + 352U);
    header->sectors = imgfmt_vdi_read_le32(raw_header + 356U);
    header->sector_size = imgfmt_vdi_read_le32(raw_header + 360U);
    header->unused1 = imgfmt_vdi_read_le32(raw_header + 364U);
    header->disk_size = imgfmt_vdi_read_le64(raw_header + 368U);
    header->block_size = imgfmt_vdi_read_le32(raw_header + 376U);
    header->block_extra = imgfmt_vdi_read_le32(raw_header + 380U);
    header->blocks_in_image = imgfmt_vdi_read_le32(raw_header + 384U);
    header->blocks_allocated = imgfmt_vdi_read_le32(raw_header + 388U);
    memcpy(header->uuid_image, raw_header + 392U, sizeof(header->uuid_image));
    memcpy(header->uuid_last_snap, raw_header + 408U, sizeof(header->uuid_last_snap));
    memcpy(header->uuid_link, raw_header + 424U, sizeof(header->uuid_link));
    memcpy(header->uuid_parent, raw_header + 440U, sizeof(header->uuid_parent));
    memcpy(header->unused2, raw_header + 456U, sizeof(header->unused2));
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_validate_header(
    const imgfmt_vdi_header* header,
    uint64_t host_size_bytes,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes)
{
    uint64_t logical_span;
    uint64_t map_end;
    uint64_t padded_map_bytes;

    if ((header == NULL) || (block_map_bytes == NULL) || (block_map_padded_bytes == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (header->signature != IMGFMT_VDI_SIGNATURE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header->sector_size != IMGFMT_VDI_SECTOR_SIZE) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header->block_size != IMGFMT_VDI_DEFAULT_BLOCK_SIZE) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header->block_extra != 0U) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((header->offset_bmap % IMGFMT_VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header->offset_data % IMGFMT_VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->blocks_allocated > header->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    logical_span = (uint64_t)header->blocks_in_image * (uint64_t)header->block_size;
    if (header->disk_size > logical_span) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *block_map_bytes = header->blocks_in_image * (uint32_t)sizeof(uint32_t);
    padded_map_bytes = (uint64_t)imgfmt_vdi_round_up_u32(*block_map_bytes, IMGFMT_VDI_SECTOR_SIZE);
    if (padded_map_bytes > UINT32_MAX) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *block_map_padded_bytes = (uint32_t)padded_map_bytes;
    map_end = (uint64_t)header->offset_bmap + padded_map_bytes;
    if (map_end > header->offset_data) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->offset_data > host_size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_load_header(img_io* host_io, imgfmt_vdi_file_context* context)
{
    unsigned char raw_header[512];
    img_status status;

    if ((host_io == NULL) || (context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = img_io_read_at(host_io, 0U, raw_header, sizeof(raw_header));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_decode_header(raw_header, &context->header);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return imgfmt_vdi_validate_header(
        &context->header,
        host_io->size_bytes,
        &context->block_map_bytes,
        &context->block_map_padded_bytes);
}

static img_status imgfmt_vdi_load_block_map(img_io* host_io, imgfmt_vdi_file_context* context)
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
        context->block_map[index] = imgfmt_vdi_read_le32(raw_block_map + ((size_t)index * sizeof(uint32_t)));
    }
    free(raw_block_map);
    return IMG_STATUS_OK;
}

static img_status vdi_file_read_at(img_file* file, uint64_t offset, void* data, size_t length)
{
    imgfmt_vdi_file_context* context;
    unsigned char* output;
    uint64_t remaining;
    uint64_t current_offset;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (imgfmt_vdi_file_context*)file->context;
    output = (unsigned char*)data;
    remaining = (uint64_t)length;
    current_offset = offset;

    while (remaining > 0U) {
        uint32_t block_index;
        uint32_t offset_in_block;
        uint32_t block_entry;
        uint32_t chunk_size;
        uint64_t host_offset;
        img_status status;

        block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        chunk_size = context->header.block_size - offset_in_block;
        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }

        status = imgfmt_vdi_resolve_block_read(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        if (imgfmt_vdi_block_is_unallocated(block_entry)) {
            memset(output, 0, chunk_size);
        } else {
            status = img_io_read_at(context->host_io, host_offset, output, chunk_size);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }

        current_offset += (uint64_t)chunk_size;
        output += chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

static img_status vdi_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length)
{
    (void)file;
    (void)offset;
    (void)data;
    (void)length;
    return IMG_STATUS_NOT_IMPLEMENTED;
}

static img_status vdi_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value)
{
    (void)file;
    (void)offset;
    (void)length;
    (void)value;
    return IMG_STATUS_NOT_IMPLEMENTED;
}

static img_status vdi_file_flush(img_file* file)
{
    imgfmt_vdi_file_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (imgfmt_vdi_file_context*)file->context;
    return img_io_flush(context->host_io);
}

static void vdi_file_close(img_file* file)
{
    imgfmt_vdi_file_context* context;

    if (file == NULL) {
        return;
    }
    if (file->context != NULL) {
        context = (imgfmt_vdi_file_context*)file->context;
        free(context->block_map);
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(file, 0, sizeof(*file));
}

img_status imgfmt_vdi_file_open(img_io* host_io, img_file* vdi_file)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    if ((host_io == NULL) || (vdi_file == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((host_io->read_at == NULL) ||
        (host_io->write_at == NULL) ||
        (host_io->fill_range == NULL) ||
        (host_io->resize == NULL) ||
        (host_io->flush == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    context = (imgfmt_vdi_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    context->host_io = host_io;

    status = imgfmt_vdi_load_header(host_io, context);
    if (status != IMG_STATUS_OK) {
        free(context);
        return status;
    }
    status = imgfmt_vdi_load_block_map(host_io, context);
    if (status != IMG_STATUS_OK) {
        free(context);
        return status;
    }

    memset(vdi_file, 0, sizeof(*vdi_file));
    vdi_file->context = context;
    vdi_file->size_bytes = context->header.disk_size;
    vdi_file->read_at = vdi_file_read_at;
    vdi_file->write_at = vdi_file_write_at;
    vdi_file->fill_range = vdi_file_fill_range;
    vdi_file->flush = vdi_file_flush;
    vdi_file->close = vdi_file_close;
    return IMG_STATUS_OK;
}
