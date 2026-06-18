#include "imgfmt/imgfmt_vdi.h"

#include <stdlib.h>
#include <string.h>

#define IMGFMT_VDI_SIGNATURE UINT32_C(0xbeda107f)
#define IMGFMT_VDI_SECTOR_SIZE UINT32_C(512)
#define IMGFMT_VDI_DEFAULT_BLOCK_SIZE UINT32_C(1048576)

#define IMGFMT_VDI_BLOCK_FREE UINT32_C(0xffffffff)
#define IMGFMT_VDI_BLOCK_ZERO UINT32_C(0xfffffffe)

#define IMGFMT_VDI_IMAGE_TYPE_DYNAMIC UINT32_C(1)
#define IMGFMT_VDI_VERSION_UINT32 UINT32_C(0x00010001)
#define IMGFMT_VDI_HEADER_SIZE_UINT32 UINT32_C(512)
#define IMGFMT_VDI_MIN_FILE_INFO "<<< Oracle VM VirtualBox Disk Image >>>"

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

static img_status imgfmt_vdi_store_header(imgfmt_vdi_file_context* context);
static img_status imgfmt_vdi_store_block_map(imgfmt_vdi_file_context* context);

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

static img_status imgfmt_vdi_resolve_block_write(
    imgfmt_vdi_file_context* context,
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
    if (imgfmt_vdi_block_is_unallocated(entry)) {
        uint64_t required_size;
        img_status status;

        if (context->header.blocks_allocated >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }

        entry = context->header.blocks_allocated;
        required_size = (uint64_t)context->header.offset_data +
                        (((uint64_t)entry + 1U) * (uint64_t)context->header.block_size) +
                        (uint64_t)context->header.block_extra;
        if (required_size > context->host_io->size_bytes) {
            status = img_io_resize(context->host_io, required_size);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }

        status = img_io_fill_range(
            context->host_io,
            (uint64_t)context->header.offset_data +
                ((uint64_t)entry * (uint64_t)context->header.block_size) +
                (uint64_t)context->header.block_extra,
            context->header.block_size,
            0U);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        context->block_map[block_index] = entry;
        context->header.blocks_allocated += 1U;
    }

    if (entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *block_entry = entry;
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

static img_status imgfmt_vdi_initialize_dynamic_layout(
    imgfmt_vdi_file_context* context,
    uint64_t disk_size_bytes)
{
    uint64_t blocks64;
    uint64_t required_size;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (disk_size_bytes == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((disk_size_bytes % IMGFMT_VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    blocks64 = disk_size_bytes / IMGFMT_VDI_DEFAULT_BLOCK_SIZE;
    if ((disk_size_bytes % IMGFMT_VDI_DEFAULT_BLOCK_SIZE) != 0U) {
        blocks64 += 1U;
    }
    if ((blocks64 == 0U) || (blocks64 > UINT32_MAX)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    block_map_bytes = (uint32_t)blocks64 * (uint32_t)sizeof(uint32_t);
    block_map_padded_bytes = imgfmt_vdi_round_up_u32(block_map_bytes, IMGFMT_VDI_SECTOR_SIZE);
    required_size = (uint64_t)IMGFMT_VDI_HEADER_SIZE_UINT32 +
                    (uint64_t)block_map_padded_bytes;

    memset(&context->header, 0, sizeof(context->header));
    memcpy(context->header.text, IMGFMT_VDI_MIN_FILE_INFO, sizeof(IMGFMT_VDI_MIN_FILE_INFO) - 1U);
    context->header.signature = IMGFMT_VDI_SIGNATURE;
    context->header.version = IMGFMT_VDI_VERSION_UINT32;
    context->header.header_size = IMGFMT_VDI_HEADER_SIZE_UINT32;
    context->header.image_type = IMGFMT_VDI_IMAGE_TYPE_DYNAMIC;
    context->header.image_flags = 0U;
    context->header.offset_bmap = IMGFMT_VDI_HEADER_SIZE_UINT32;
    context->header.offset_data = IMGFMT_VDI_HEADER_SIZE_UINT32 + block_map_padded_bytes;
    context->header.cylinders = 0U;
    context->header.heads = 0U;
    context->header.sectors = 0U;
    context->header.sector_size = IMGFMT_VDI_SECTOR_SIZE;
    context->header.unused1 = 0U;
    context->header.disk_size = disk_size_bytes;
    context->header.block_size = IMGFMT_VDI_DEFAULT_BLOCK_SIZE;
    context->header.block_extra = 0U;
    context->header.blocks_in_image = (uint32_t)blocks64;
    context->header.blocks_allocated = 0U;

    context->block_map_bytes = block_map_bytes;
    context->block_map_padded_bytes = block_map_padded_bytes;
    context->block_map = (uint32_t*)calloc((size_t)context->header.blocks_in_image, sizeof(uint32_t));
    if (context->block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    {
        uint32_t index;

        for (index = 0U; index < context->header.blocks_in_image; ++index) {
            context->block_map[index] = IMGFMT_VDI_BLOCK_FREE;
        }
    }

    if (required_size > context->host_io->size_bytes) {
        status = img_io_resize(context->host_io, required_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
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
    if (header->disk_size == 0U) {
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

static img_status imgfmt_vdi_store_header(imgfmt_vdi_file_context* context)
{
    unsigned char raw_header[512];

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(raw_header, 0, sizeof(raw_header));
    memcpy(raw_header, context->header.text, sizeof(context->header.text));
    imgfmt_vdi_write_le32(raw_header + 64U, context->header.signature);
    imgfmt_vdi_write_le32(raw_header + 68U, context->header.version);
    imgfmt_vdi_write_le32(raw_header + 72U, context->header.header_size);
    imgfmt_vdi_write_le32(raw_header + 76U, context->header.image_type);
    imgfmt_vdi_write_le32(raw_header + 80U, context->header.image_flags);
    memcpy(raw_header + 84U, context->header.description, sizeof(context->header.description));
    imgfmt_vdi_write_le32(raw_header + 340U, context->header.offset_bmap);
    imgfmt_vdi_write_le32(raw_header + 344U, context->header.offset_data);
    imgfmt_vdi_write_le32(raw_header + 348U, context->header.cylinders);
    imgfmt_vdi_write_le32(raw_header + 352U, context->header.heads);
    imgfmt_vdi_write_le32(raw_header + 356U, context->header.sectors);
    imgfmt_vdi_write_le32(raw_header + 360U, context->header.sector_size);
    imgfmt_vdi_write_le32(raw_header + 364U, context->header.unused1);
    imgfmt_vdi_write_le64(raw_header + 368U, context->header.disk_size);
    imgfmt_vdi_write_le32(raw_header + 376U, context->header.block_size);
    imgfmt_vdi_write_le32(raw_header + 380U, context->header.block_extra);
    imgfmt_vdi_write_le32(raw_header + 384U, context->header.blocks_in_image);
    imgfmt_vdi_write_le32(raw_header + 388U, context->header.blocks_allocated);
    memcpy(raw_header + 392U, context->header.uuid_image, sizeof(context->header.uuid_image));
    memcpy(raw_header + 408U, context->header.uuid_last_snap, sizeof(context->header.uuid_last_snap));
    memcpy(raw_header + 424U, context->header.uuid_link, sizeof(context->header.uuid_link));
    memcpy(raw_header + 440U, context->header.uuid_parent, sizeof(context->header.uuid_parent));
    memcpy(raw_header + 456U, context->header.unused2, sizeof(context->header.unused2));
    return img_io_write_at(context->host_io, 0U, raw_header, sizeof(raw_header));
}

static img_status imgfmt_vdi_store_block_map(imgfmt_vdi_file_context* context)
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
    imgfmt_vdi_file_context* context;
    const unsigned char* input;
    uint64_t remaining;
    uint64_t current_offset;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (imgfmt_vdi_file_context*)file->context;
    input = (const unsigned char*)data;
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

        status = imgfmt_vdi_resolve_block_write(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)block_entry;

        status = img_io_write_at(context->host_io, host_offset, input, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        current_offset += (uint64_t)chunk_size;
        input += chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

static img_status vdi_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value)
{
    imgfmt_vdi_file_context* context;
    uint64_t remaining;
    uint64_t current_offset;

    if ((file == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (imgfmt_vdi_file_context*)file->context;
    remaining = length;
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

        status = imgfmt_vdi_resolve_block_write(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)block_entry;

        status = img_io_fill_range(context->host_io, host_offset, chunk_size, value);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

static img_status vdi_file_flush(img_file* file)
{
    imgfmt_vdi_file_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (imgfmt_vdi_file_context*)file->context;
    {
        img_status status;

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

img_status imgfmt_vdi_file_open_with_options(
    img_io* host_io,
    const imgfmt_vdi_file_options* options,
    img_file* vdi_file)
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

    if (host_io->size_bytes == 0U) {
        if ((options == NULL) || !options->has_create_disk_size) {
            free(context);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = imgfmt_vdi_initialize_dynamic_layout(context, options->create_disk_size_bytes);
        if (status != IMG_STATUS_OK) {
            free(context->block_map);
            free(context);
            return status;
        }
    } else {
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

img_status imgfmt_vdi_file_open(img_io* host_io, img_file* vdi_file)
{
    return imgfmt_vdi_file_open_with_options(host_io, NULL, vdi_file);
}
