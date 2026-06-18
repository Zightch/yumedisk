#include "imgfmt/imgfmt_vdi.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IMGFMT_VDI_SIGNATURE UINT32_C(0xbeda107f)
#define IMGFMT_VDI_SECTOR_SIZE UINT32_C(512)
#define IMGFMT_VDI_DEFAULT_BLOCK_SIZE UINT32_C(1048576)
#define IMGFMT_VDI_DATA_ALIGNMENT UINT32_C(1048576)
#define IMGFMT_VDI_PRE_HEADER_SIZE UINT32_C(72)
#define IMGFMT_VDI_HEADER_SIZE_UINT32 UINT32_C(400)
#define IMGFMT_VDI_VERSION_UINT32 UINT32_C(0x00010001)
#define IMGFMT_VDI_FILE_INFO "<<< Oracle VirtualBox Disk Image >>>\n"

#define IMGFMT_VDI_BLOCK_FREE UINT32_C(0xffffffff)
#define IMGFMT_VDI_BLOCK_ZERO UINT32_C(0xfffffffe)

typedef struct imgfmt_vdi_pre_header {
    char text[64];
    uint32_t signature;
    uint32_t version;
} imgfmt_vdi_pre_header;

typedef struct imgfmt_vdi_header {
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
    uint32_t lchs_cylinders;
    uint32_t lchs_heads;
    uint32_t lchs_sectors;
    uint32_t lchs_sector_size;
} imgfmt_vdi_header;

typedef struct imgfmt_vdi_file_context {
    img_io* host_io;
    imgfmt_vdi_pre_header pre_header;
    imgfmt_vdi_header header;
    uint32_t* block_map;
    unsigned char* allocated_entries;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint32_t total_block_span;
    uint32_t data_alignment;
    uint32_t next_block_entry;
} imgfmt_vdi_file_context;

static img_status imgfmt_vdi_store_pre_header(imgfmt_vdi_file_context* context);
static img_status imgfmt_vdi_store_header(imgfmt_vdi_file_context* context);
static img_status imgfmt_vdi_store_block_map(imgfmt_vdi_file_context* context);
static img_status vdi_file_read_at(img_file* file, uint64_t offset, void* data, size_t length);
static img_status vdi_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length);
static img_status vdi_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value);
static img_status vdi_file_flush(img_file* file);
static void vdi_file_close(img_file* file);
static img_status imgfmt_vdi_sync(imgfmt_vdi_file_context* context);
static img_status imgfmt_vdi_get_context(img_file* file, imgfmt_vdi_file_context** context);
static img_status imgfmt_vdi_build_reverse_block_map(
    const imgfmt_vdi_file_context* context,
    uint32_t* reverse_block_map);
static img_status imgfmt_vdi_copy_host_range(
    img_io* host_io,
    uint64_t dst_offset,
    uint64_t src_offset,
    uint64_t length);
static img_status imgfmt_vdi_block_data_is_zero(
    const imgfmt_vdi_file_context* context,
    uint32_t block_entry,
    int* is_zero);
static img_status imgfmt_vdi_discard_block_with_reverse_map(
    imgfmt_vdi_file_context* context,
    uint32_t logical_block_index,
    uint32_t* reverse_block_map);
static img_status imgfmt_vdi_pack_allocated_entries(
    imgfmt_vdi_file_context* context,
    uint32_t* reverse_block_map);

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

static int imgfmt_vdi_is_power_of_two_u32(uint32_t value)
{
    return (value != 0U) && ((value & (value - 1U)) == 0U);
}

static int imgfmt_vdi_block_is_unallocated(uint32_t block_entry)
{
    return block_entry >= IMGFMT_VDI_BLOCK_ZERO;
}

static int imgfmt_vdi_is_supported_image_type(uint32_t image_type)
{
    return (image_type == IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) ||
           (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED);
}

static void imgfmt_vdi_zero_uuid(unsigned char* uuid)
{
    if (uuid != NULL) {
        memset(uuid, 0, 16U);
    }
}

static int imgfmt_vdi_uuid_is_zero(const unsigned char* uuid)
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

static void imgfmt_vdi_uuid_generate(unsigned char* uuid)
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

static void imgfmt_vdi_mark_modified(imgfmt_vdi_file_context* context)
{
    if (context == NULL) {
        return;
    }
    imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
}

static void imgfmt_vdi_fill_file_info(
    const imgfmt_vdi_file_context* context,
    imgfmt_vdi_file_info* info)
{
    if ((context == NULL) || (info == NULL)) {
        return;
    }

    memset(info, 0, sizeof(*info));
    info->image_type = context->header.image_type;
    info->disk_size_bytes = context->header.disk_size;
    info->block_size_bytes = context->header.block_size;
    info->block_extra_bytes = context->header.block_extra;
    info->blocks_in_image = context->header.blocks_in_image;
    info->blocks_allocated = context->header.blocks_allocated;
    info->host_size_bytes = context->host_io->size_bytes;
}

static void imgfmt_vdi_fill_repair_result(
    const imgfmt_vdi_file_context* context,
    uint32_t applied_flags,
    imgfmt_vdi_repair_result* result)
{
    if ((context == NULL) || (result == NULL)) {
        return;
    }

    memset(result, 0, sizeof(*result));
    result->applied_flags = applied_flags;
    result->blocks_allocated = context->header.blocks_allocated;
    result->host_size_bytes = context->host_io->size_bytes;
}

static img_status imgfmt_vdi_rebuild_allocation_state(imgfmt_vdi_file_context* context)
{
    uint32_t block_index;
    uint32_t entry;
    uint32_t used_count;
    uint32_t max_entry;
    uint64_t required_size;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    free(context->allocated_entries);
    context->allocated_entries = NULL;
    context->next_block_entry = context->header.blocks_in_image;

    if (context->header.blocks_in_image == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    context->allocated_entries = (unsigned char*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(unsigned char));
    if (context->allocated_entries == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    used_count = 0U;
    max_entry = 0U;
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        entry = context->block_map[block_index];
        if (imgfmt_vdi_block_is_unallocated(entry)) {
            continue;
        }
        if (entry >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (context->allocated_entries[entry] != 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        context->allocated_entries[entry] = 1U;
        used_count += 1U;
        if (entry > max_entry) {
            max_entry = entry;
        }
    }

    if (used_count != context->header.blocks_allocated) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (used_count != 0U) {
        required_size = (uint64_t)context->header.offset_data +
                        (((uint64_t)max_entry + 1U) * (uint64_t)context->total_block_span);
        if (required_size > context->host_io->size_bytes) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    context->next_block_entry = 0U;
    while ((context->next_block_entry < context->header.blocks_in_image) &&
           (context->allocated_entries[context->next_block_entry] != 0U)) {
        context->next_block_entry += 1U;
    }
    return IMG_STATUS_OK;
}

static uint32_t imgfmt_vdi_get_create_image_type(const imgfmt_vdi_file_options* options)
{
    if ((options != NULL) && options->has_create_image_type) {
        return options->create_image_type;
    }
    return IMGFMT_VDI_IMAGE_TYPE_DYNAMIC;
}

static uint32_t imgfmt_vdi_get_create_block_size(const imgfmt_vdi_file_options* options)
{
    if ((options != NULL) && options->has_create_block_size) {
        return options->create_block_size_bytes;
    }
    return IMGFMT_VDI_DEFAULT_BLOCK_SIZE;
}

static uint32_t imgfmt_vdi_get_create_block_extra(const imgfmt_vdi_file_options* options)
{
    if ((options != NULL) && options->has_create_block_extra) {
        return options->create_block_extra_bytes;
    }
    return 0U;
}

static img_status imgfmt_vdi_calculate_layout(
    uint64_t disk_size_bytes,
    uint32_t block_size,
    uint32_t block_extra,
    uint32_t data_alignment,
    uint32_t* blocks_in_image,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes,
    uint32_t* offset_bmap,
    uint32_t* offset_data,
    uint32_t* total_block_span)
{
    uint64_t blocks64;
    uint64_t map_bytes64;
    uint32_t raw_offset_bmap;
    uint32_t raw_offset_data;

    if ((blocks_in_image == NULL) ||
        (block_map_bytes == NULL) ||
        (block_map_padded_bytes == NULL) ||
        (offset_bmap == NULL) ||
        (offset_data == NULL) ||
        (total_block_span == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (disk_size_bytes == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((disk_size_bytes % IMGFMT_VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!imgfmt_vdi_is_power_of_two_u32(block_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_extra != 0U) {
        if (!imgfmt_vdi_is_power_of_two_u32(block_extra)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    }
    if ((data_alignment == 0U) || !imgfmt_vdi_is_power_of_two_u32(data_alignment)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    blocks64 = disk_size_bytes / block_size;
    if ((disk_size_bytes % block_size) != 0U) {
        blocks64 += 1U;
    }
    if ((blocks64 == 0U) || (blocks64 > UINT32_MAX)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *total_block_span = block_size + block_extra;
    if (*total_block_span < block_size) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    map_bytes64 = blocks64 * (uint64_t)sizeof(uint32_t);
    if (map_bytes64 > UINT32_MAX) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *blocks_in_image = (uint32_t)blocks64;
    *block_map_bytes = (uint32_t)map_bytes64;
    *block_map_padded_bytes = imgfmt_vdi_round_up_u32(*block_map_bytes, IMGFMT_VDI_SECTOR_SIZE);

    raw_offset_bmap = imgfmt_vdi_round_up_u32(
        IMGFMT_VDI_PRE_HEADER_SIZE + IMGFMT_VDI_HEADER_SIZE_UINT32,
        data_alignment);
    if (raw_offset_bmap < (IMGFMT_VDI_PRE_HEADER_SIZE + IMGFMT_VDI_HEADER_SIZE_UINT32)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    raw_offset_data = imgfmt_vdi_round_up_u32(
        raw_offset_bmap + *block_map_bytes,
        data_alignment);
    if (raw_offset_data < raw_offset_bmap) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *offset_bmap = raw_offset_bmap;
    *offset_data = raw_offset_data;
    return IMG_STATUS_OK;
}

static uint64_t imgfmt_vdi_get_block_host_base(
    const imgfmt_vdi_file_context* context,
    uint32_t block_entry)
{
    return (uint64_t)context->header.offset_data +
           ((uint64_t)block_entry * (uint64_t)context->total_block_span);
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

    *host_offset = imgfmt_vdi_get_block_host_base(context, entry) +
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
        img_status status;
        uint64_t required_size;
        uint64_t block_base;

        if (context->header.image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (context->header.blocks_allocated >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }

        entry = context->next_block_entry;
        block_base = imgfmt_vdi_get_block_host_base(context, entry);
        required_size = block_base + (uint64_t)context->total_block_span;
        if (required_size > context->host_io->size_bytes) {
            status = img_io_resize(context->host_io, required_size);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }

        if (context->header.block_extra != 0U) {
            status = img_io_fill_range(
                context->host_io,
                block_base,
                context->header.block_extra,
                0U);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        status = img_io_fill_range(
            context->host_io,
            block_base + (uint64_t)context->header.block_extra,
            context->header.block_size,
            0U);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        context->block_map[block_index] = entry;
        context->allocated_entries[entry] = 1U;
        context->header.blocks_allocated += 1U;
        context->next_block_entry = entry + 1U;
        while ((context->next_block_entry < context->header.blocks_in_image) &&
               (context->allocated_entries[context->next_block_entry] != 0U)) {
            context->next_block_entry += 1U;
        }
    }

    if (entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *block_entry = entry;
    *host_offset = imgfmt_vdi_get_block_host_base(context, entry) +
                   (uint64_t)context->header.block_extra +
                   (uint64_t)offset_in_block;
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_initialize_layout(
    imgfmt_vdi_file_context* context,
    const imgfmt_vdi_file_options* options)
{
    uint32_t image_type;
    uint32_t block_size;
    uint32_t block_extra;
    uint32_t blocks_in_image;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint32_t offset_bmap;
    uint32_t offset_data;
    uint32_t total_block_span;
    uint32_t index;
    uint64_t initial_size;
    img_status status;

    if ((context == NULL) || (options == NULL) || !options->has_create_disk_size) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    image_type = imgfmt_vdi_get_create_image_type(options);
    block_size = imgfmt_vdi_get_create_block_size(options);
    block_extra = imgfmt_vdi_get_create_block_extra(options);
    if (!imgfmt_vdi_is_supported_image_type(image_type)) {
        return IMG_STATUS_UNSUPPORTED;
    }

    status = imgfmt_vdi_calculate_layout(
        options->create_disk_size_bytes,
        block_size,
        block_extra,
        IMGFMT_VDI_DATA_ALIGNMENT,
        &blocks_in_image,
        &block_map_bytes,
        &block_map_padded_bytes,
        &offset_bmap,
        &offset_data,
        &total_block_span);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    memset(&context->pre_header, 0, sizeof(context->pre_header));
    memcpy(
        context->pre_header.text,
        IMGFMT_VDI_FILE_INFO,
        sizeof(IMGFMT_VDI_FILE_INFO) - 1U);
    context->pre_header.signature = IMGFMT_VDI_SIGNATURE;
    context->pre_header.version = IMGFMT_VDI_VERSION_UINT32;

    memset(&context->header, 0, sizeof(context->header));
    context->header.header_size = IMGFMT_VDI_HEADER_SIZE_UINT32;
    context->header.image_type = image_type;
    context->header.image_flags = 0U;
    context->header.offset_bmap = offset_bmap;
    context->header.offset_data = offset_data;
    context->header.sector_size = IMGFMT_VDI_SECTOR_SIZE;
    context->header.disk_size = options->create_disk_size_bytes;
    context->header.block_size = block_size;
    context->header.block_extra = block_extra;
    context->header.blocks_in_image = blocks_in_image;
    context->header.blocks_allocated =
        (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) ? blocks_in_image : 0U;
    context->header.lchs_sector_size = IMGFMT_VDI_SECTOR_SIZE;
    imgfmt_vdi_uuid_generate(context->header.uuid_image);
    imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
    imgfmt_vdi_zero_uuid(context->header.uuid_link);
    imgfmt_vdi_zero_uuid(context->header.uuid_parent);

    context->block_map_bytes = block_map_bytes;
    context->block_map_padded_bytes = block_map_padded_bytes;
    context->total_block_span = total_block_span;
    context->data_alignment = IMGFMT_VDI_DATA_ALIGNMENT;
    context->next_block_entry =
        (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) ? blocks_in_image : 0U;
    context->block_map = (uint32_t*)calloc((size_t)blocks_in_image, sizeof(uint32_t));
    if (context->block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    for (index = 0U; index < blocks_in_image; ++index) {
        if (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) {
            context->block_map[index] = index;
        } else {
            context->block_map[index] = IMGFMT_VDI_BLOCK_FREE;
        }
    }

    initial_size = (uint64_t)offset_data;
    if (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) {
        initial_size += (uint64_t)blocks_in_image * (uint64_t)total_block_span;
    }
    if (initial_size > context->host_io->size_bytes) {
        status = img_io_resize(context->host_io, initial_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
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

static img_status imgfmt_vdi_decode_pre_header(
    const unsigned char* raw_pre_header,
    imgfmt_vdi_pre_header* pre_header)
{
    if ((raw_pre_header == NULL) || (pre_header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(pre_header, 0, sizeof(*pre_header));
    memcpy(pre_header->text, raw_pre_header, sizeof(pre_header->text));
    pre_header->signature = imgfmt_vdi_read_le32(raw_pre_header + 64U);
    pre_header->version = imgfmt_vdi_read_le32(raw_pre_header + 68U);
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
    header->header_size = imgfmt_vdi_read_le32(raw_header + 0U);
    header->image_type = imgfmt_vdi_read_le32(raw_header + 4U);
    header->image_flags = imgfmt_vdi_read_le32(raw_header + 8U);
    memcpy(header->description, raw_header + 12U, sizeof(header->description));
    header->offset_bmap = imgfmt_vdi_read_le32(raw_header + 268U);
    header->offset_data = imgfmt_vdi_read_le32(raw_header + 272U);
    header->cylinders = imgfmt_vdi_read_le32(raw_header + 276U);
    header->heads = imgfmt_vdi_read_le32(raw_header + 280U);
    header->sectors = imgfmt_vdi_read_le32(raw_header + 284U);
    header->sector_size = imgfmt_vdi_read_le32(raw_header + 288U);
    header->unused1 = imgfmt_vdi_read_le32(raw_header + 292U);
    header->disk_size = imgfmt_vdi_read_le64(raw_header + 296U);
    header->block_size = imgfmt_vdi_read_le32(raw_header + 304U);
    header->block_extra = imgfmt_vdi_read_le32(raw_header + 308U);
    header->blocks_in_image = imgfmt_vdi_read_le32(raw_header + 312U);
    header->blocks_allocated = imgfmt_vdi_read_le32(raw_header + 316U);
    memcpy(header->uuid_image, raw_header + 320U, sizeof(header->uuid_image));
    memcpy(header->uuid_last_snap, raw_header + 336U, sizeof(header->uuid_last_snap));
    memcpy(header->uuid_link, raw_header + 352U, sizeof(header->uuid_link));
    memcpy(header->uuid_parent, raw_header + 368U, sizeof(header->uuid_parent));
    header->lchs_cylinders = imgfmt_vdi_read_le32(raw_header + 384U);
    header->lchs_heads = imgfmt_vdi_read_le32(raw_header + 388U);
    header->lchs_sectors = imgfmt_vdi_read_le32(raw_header + 392U);
    header->lchs_sector_size = imgfmt_vdi_read_le32(raw_header + 396U);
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

static img_status imgfmt_vdi_load_header(img_io* host_io, imgfmt_vdi_file_context* context)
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
        context->block_map[index] = imgfmt_vdi_read_le32(
            raw_block_map + ((size_t)index * sizeof(uint32_t)));
    }
    free(raw_block_map);
    return imgfmt_vdi_rebuild_allocation_state(context);
}

static img_status imgfmt_vdi_store_pre_header(imgfmt_vdi_file_context* context)
{
    unsigned char raw_pre_header[IMGFMT_VDI_PRE_HEADER_SIZE];

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(raw_pre_header, 0, sizeof(raw_pre_header));
    memcpy(raw_pre_header, context->pre_header.text, sizeof(context->pre_header.text));
    imgfmt_vdi_write_le32(raw_pre_header + 64U, context->pre_header.signature);
    imgfmt_vdi_write_le32(raw_pre_header + 68U, context->pre_header.version);
    return img_io_write_at(context->host_io, 0U, raw_pre_header, sizeof(raw_pre_header));
}

static img_status imgfmt_vdi_store_header(imgfmt_vdi_file_context* context)
{
    unsigned char raw_header[IMGFMT_VDI_HEADER_SIZE_UINT32];

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(raw_header, 0, sizeof(raw_header));
    imgfmt_vdi_write_le32(raw_header + 0U, context->header.header_size);
    imgfmt_vdi_write_le32(raw_header + 4U, context->header.image_type);
    imgfmt_vdi_write_le32(raw_header + 8U, context->header.image_flags);
    memcpy(raw_header + 12U, context->header.description, sizeof(context->header.description));
    imgfmt_vdi_write_le32(raw_header + 268U, context->header.offset_bmap);
    imgfmt_vdi_write_le32(raw_header + 272U, context->header.offset_data);
    imgfmt_vdi_write_le32(raw_header + 276U, context->header.cylinders);
    imgfmt_vdi_write_le32(raw_header + 280U, context->header.heads);
    imgfmt_vdi_write_le32(raw_header + 284U, context->header.sectors);
    imgfmt_vdi_write_le32(raw_header + 288U, context->header.sector_size);
    imgfmt_vdi_write_le32(raw_header + 292U, context->header.unused1);
    imgfmt_vdi_write_le64(raw_header + 296U, context->header.disk_size);
    imgfmt_vdi_write_le32(raw_header + 304U, context->header.block_size);
    imgfmt_vdi_write_le32(raw_header + 308U, context->header.block_extra);
    imgfmt_vdi_write_le32(raw_header + 312U, context->header.blocks_in_image);
    imgfmt_vdi_write_le32(raw_header + 316U, context->header.blocks_allocated);
    memcpy(raw_header + 320U, context->header.uuid_image, sizeof(context->header.uuid_image));
    memcpy(raw_header + 336U, context->header.uuid_last_snap, sizeof(context->header.uuid_last_snap));
    memcpy(raw_header + 352U, context->header.uuid_link, sizeof(context->header.uuid_link));
    memcpy(raw_header + 368U, context->header.uuid_parent, sizeof(context->header.uuid_parent));
    imgfmt_vdi_write_le32(raw_header + 384U, context->header.lchs_cylinders);
    imgfmt_vdi_write_le32(raw_header + 388U, context->header.lchs_heads);
    imgfmt_vdi_write_le32(raw_header + 392U, context->header.lchs_sectors);
    imgfmt_vdi_write_le32(raw_header + 396U, context->header.lchs_sector_size);
    return img_io_write_at(
        context->host_io,
        IMGFMT_VDI_PRE_HEADER_SIZE,
        raw_header,
        sizeof(raw_header));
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

static img_status imgfmt_vdi_sync(imgfmt_vdi_file_context* context)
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

static img_status imgfmt_vdi_get_context(img_file* file, imgfmt_vdi_file_context** context)
{
    if ((file == NULL) || (context == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((file->read_at != vdi_file_read_at) ||
        (file->write_at != vdi_file_write_at) ||
        (file->fill_range != vdi_file_fill_range) ||
        (file->flush != vdi_file_flush) ||
        (file->close != vdi_file_close)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    *context = (imgfmt_vdi_file_context*)file->context;
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_build_reverse_block_map(
    const imgfmt_vdi_file_context* context,
    uint32_t* reverse_block_map)
{
    uint32_t block_index;
    uint32_t entry;

    if ((context == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        reverse_block_map[block_index] = IMGFMT_VDI_BLOCK_FREE;
    }
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        entry = context->block_map[block_index];
        if (imgfmt_vdi_block_is_unallocated(entry)) {
            continue;
        }
        if (entry >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (reverse_block_map[entry] != IMGFMT_VDI_BLOCK_FREE) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        reverse_block_map[entry] = block_index;
    }
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_copy_host_range(
    img_io* host_io,
    uint64_t dst_offset,
    uint64_t src_offset,
    uint64_t length)
{
    unsigned char buffer[64U * 1024U];
    uint64_t copied;

    if (host_io == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    copied = 0U;
    while (copied < length) {
        size_t chunk_size = sizeof(buffer);
        img_status status;

        if ((uint64_t)chunk_size > (length - copied)) {
            chunk_size = (size_t)(length - copied);
        }
        status = img_io_read_at(host_io, src_offset + copied, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = img_io_write_at(host_io, dst_offset + copied, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        copied += (uint64_t)chunk_size;
    }
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_block_data_is_zero(
    const imgfmt_vdi_file_context* context,
    uint32_t block_entry,
    int* is_zero)
{
    unsigned char buffer[64U * 1024U];
    uint64_t base_offset;
    uint64_t remaining;
    uint64_t current_offset;

    if ((context == NULL) || (is_zero == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *is_zero = 1;
    base_offset = imgfmt_vdi_get_block_host_base(context, block_entry) +
                  (uint64_t)context->header.block_extra;
    remaining = context->header.block_size;
    current_offset = base_offset;
    while (remaining > 0U) {
        size_t chunk_size = sizeof(buffer);
        uint32_t index;
        img_status status;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (size_t)remaining;
        }
        status = img_io_read_at(context->host_io, current_offset, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        for (index = 0U; index < chunk_size; ++index) {
            if (buffer[index] != 0U) {
                *is_zero = 0;
                return IMG_STATUS_OK;
            }
        }
        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_discard_block_with_reverse_map(
    imgfmt_vdi_file_context* context,
    uint32_t logical_block_index,
    uint32_t* reverse_block_map)
{
    uint32_t entry;
    uint32_t last_entry;

    if ((context == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (logical_block_index >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    entry = context->block_map[logical_block_index];
    if (imgfmt_vdi_block_is_unallocated(entry)) {
        context->block_map[logical_block_index] = IMGFMT_VDI_BLOCK_ZERO;
        return IMG_STATUS_OK;
    }
    if ((context->header.blocks_allocated == 0U) || (entry >= context->header.blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    last_entry = context->header.blocks_in_image;
    while (last_entry > 0U) {
        last_entry -= 1U;
        if (reverse_block_map[last_entry] != IMGFMT_VDI_BLOCK_FREE) {
            break;
        }
    }
    if (reverse_block_map[last_entry] == IMGFMT_VDI_BLOCK_FREE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (entry != last_entry) {
        uint32_t moved_logical_block = reverse_block_map[last_entry];
        img_status status;

        if (moved_logical_block >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = imgfmt_vdi_copy_host_range(
            context->host_io,
            imgfmt_vdi_get_block_host_base(context, entry),
            imgfmt_vdi_get_block_host_base(context, last_entry),
            context->total_block_span);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        context->block_map[moved_logical_block] = entry;
        reverse_block_map[entry] = moved_logical_block;
    }

    reverse_block_map[last_entry] = IMGFMT_VDI_BLOCK_FREE;
    context->block_map[logical_block_index] = IMGFMT_VDI_BLOCK_ZERO;
    context->header.blocks_allocated -= 1U;
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_pack_allocated_entries(
    imgfmt_vdi_file_context* context,
    uint32_t* reverse_block_map)
{
    uint32_t hole_index;
    uint32_t highest_used_plus_one;

    if ((context == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    highest_used_plus_one = context->header.blocks_in_image;
    while (highest_used_plus_one > 0U) {
        if (reverse_block_map[highest_used_plus_one - 1U] != IMGFMT_VDI_BLOCK_FREE) {
            break;
        }
        highest_used_plus_one -= 1U;
    }

    for (hole_index = 0U;
         (hole_index < context->header.blocks_allocated) &&
         (hole_index < highest_used_plus_one);
         ++hole_index) {
        img_status status;
        uint32_t source_entry;
        uint32_t moved_logical_block;

        if (reverse_block_map[hole_index] != IMGFMT_VDI_BLOCK_FREE) {
            continue;
        }
        while (highest_used_plus_one > 0U) {
            if (reverse_block_map[highest_used_plus_one - 1U] != IMGFMT_VDI_BLOCK_FREE) {
                break;
            }
            highest_used_plus_one -= 1U;
        }
        if ((highest_used_plus_one == 0U) || ((highest_used_plus_one - 1U) <= hole_index)) {
            break;
        }

        source_entry = highest_used_plus_one - 1U;
        moved_logical_block = reverse_block_map[source_entry];
        if (moved_logical_block >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }

        status = imgfmt_vdi_copy_host_range(
            context->host_io,
            imgfmt_vdi_get_block_host_base(context, hole_index),
            imgfmt_vdi_get_block_host_base(context, source_entry),
            context->total_block_span);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        context->block_map[moved_logical_block] = hole_index;
        reverse_block_map[hole_index] = moved_logical_block;
        reverse_block_map[source_entry] = IMGFMT_VDI_BLOCK_FREE;
    }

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
    return imgfmt_vdi_sync(context);
}

static void vdi_file_close(img_file* file)
{
    imgfmt_vdi_file_context* context;

    if (file == NULL) {
        return;
    }
    if (file->context != NULL) {
        context = (imgfmt_vdi_file_context*)file->context;
        free(context->allocated_entries);
        free(context->block_map);
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(file, 0, sizeof(*file));
}

img_status imgfmt_vdi_file_get_info(img_file* file, imgfmt_vdi_file_info* info)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (info == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    imgfmt_vdi_fill_file_info(context, info);
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_file_get_uuids(img_file* file, imgfmt_vdi_uuid_set* uuids)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (uuids == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memcpy(uuids->image_uuid, context->header.uuid_image, sizeof(uuids->image_uuid));
    memcpy(uuids->modify_uuid, context->header.uuid_last_snap, sizeof(uuids->modify_uuid));
    memcpy(uuids->link_uuid, context->header.uuid_link, sizeof(uuids->link_uuid));
    memcpy(uuids->parent_uuid, context->header.uuid_parent, sizeof(uuids->parent_uuid));
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_file_set_uuids(img_file* file, const imgfmt_vdi_uuid_set* uuids)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (uuids == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memcpy(context->header.uuid_image, uuids->image_uuid, sizeof(context->header.uuid_image));
    memcpy(context->header.uuid_last_snap, uuids->modify_uuid, sizeof(context->header.uuid_last_snap));
    memcpy(context->header.uuid_link, uuids->link_uuid, sizeof(context->header.uuid_link));
    memcpy(context->header.uuid_parent, uuids->parent_uuid, sizeof(context->header.uuid_parent));
    return imgfmt_vdi_sync(context);
}

img_status imgfmt_vdi_file_regenerate_uuids(img_file* file, uint32_t regenerate_flags)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (regenerate_flags == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_IMAGE) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_image);
    }
    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_MODIFY) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
    }
    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_LINK) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_link);
    }
    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_PARENT) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_parent);
    }
    return imgfmt_vdi_sync(context);
}

img_status imgfmt_vdi_file_check_and_repair(
    img_file* file,
    uint32_t repair_flags,
    imgfmt_vdi_repair_result* result)
{
    imgfmt_vdi_file_context* context;
    uint32_t applied_flags = 0U;
    uint32_t* reverse_block_map = NULL;
    uint32_t actual_allocated = 0U;
    uint32_t block_index;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    reverse_block_map = (uint32_t*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(uint32_t));
    if (reverse_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    if (context->header.image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) {
        uint64_t required_size = (uint64_t)context->header.offset_data +
                                 ((uint64_t)context->header.blocks_in_image *
                                  (uint64_t)context->total_block_span);

        if (context->host_io->size_bytes < required_size) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
            if (context->block_map[block_index] != block_index) {
                if ((repair_flags & IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP) == 0U) {
                    free(reverse_block_map);
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                context->block_map[block_index] = block_index;
                applied_flags |= IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP;
            }
        }
        if (context->header.blocks_allocated != context->header.blocks_in_image) {
            if ((repair_flags & IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED) == 0U) {
                free(reverse_block_map);
                return IMG_STATUS_LAYOUT_ERROR;
            }
            context->header.blocks_allocated = context->header.blocks_in_image;
            applied_flags |= IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED;
        }
    }

    status = imgfmt_vdi_build_reverse_block_map(context, reverse_block_map);
    if (status != IMG_STATUS_OK) {
        free(reverse_block_map);
        return status;
    }
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        if (reverse_block_map[block_index] != IMGFMT_VDI_BLOCK_FREE) {
            actual_allocated += 1U;
        }
    }
    if (actual_allocated != context->header.blocks_allocated) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        context->header.blocks_allocated = actual_allocated;
        applied_flags |= IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED;
    }

    if (imgfmt_vdi_uuid_is_zero(context->header.uuid_image)) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        imgfmt_vdi_uuid_generate(context->header.uuid_image);
        applied_flags |= IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO;
    }
    if (imgfmt_vdi_uuid_is_zero(context->header.uuid_last_snap)) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
        applied_flags |= IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO;
    }
    if ((!imgfmt_vdi_uuid_is_zero(context->header.uuid_link)) ||
        (!imgfmt_vdi_uuid_is_zero(context->header.uuid_parent))) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        imgfmt_vdi_zero_uuid(context->header.uuid_link);
        imgfmt_vdi_zero_uuid(context->header.uuid_parent);
        applied_flags |= IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE;
    }

    free(reverse_block_map);
    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (applied_flags != 0U) {
        imgfmt_vdi_mark_modified(context);
        status = imgfmt_vdi_sync(context);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    imgfmt_vdi_fill_repair_result(context, applied_flags, result);
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_file_discard_range(img_file* file, uint64_t offset, uint64_t length)
{
    imgfmt_vdi_file_context* context;
    uint32_t* reverse_block_map = NULL;
    uint64_t remaining;
    uint64_t current_offset;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (context->header.image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((offset >= file->size_bytes) || (length > (file->size_bytes - offset))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    reverse_block_map = (uint32_t*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(uint32_t));
    if (reverse_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    status = imgfmt_vdi_build_reverse_block_map(context, reverse_block_map);
    if (status != IMG_STATUS_OK) {
        free(reverse_block_map);
        return status;
    }

    remaining = length;
    current_offset = offset;
    while (remaining > 0U) {
        uint32_t block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        uint32_t offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        uint32_t chunk_size = context->header.block_size - offset_in_block;
        uint32_t block_entry = context->block_map[block_index];

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }
        if ((offset_in_block == 0U) && (chunk_size == context->header.block_size)) {
            status = imgfmt_vdi_discard_block_with_reverse_map(
                context,
                block_index,
                reverse_block_map);
            if (status != IMG_STATUS_OK) {
                free(reverse_block_map);
                return status;
            }
        } else if (!imgfmt_vdi_block_is_unallocated(block_entry)) {
            status = img_io_fill_range(
                context->host_io,
                imgfmt_vdi_get_block_host_base(context, block_entry) +
                    (uint64_t)context->header.block_extra +
                    (uint64_t)offset_in_block,
                chunk_size,
                0U);
            if (status != IMG_STATUS_OK) {
                free(reverse_block_map);
                return status;
            }
        }

        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    status = imgfmt_vdi_pack_allocated_entries(context, reverse_block_map);
    free(reverse_block_map);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = img_io_resize(
        context->host_io,
        (uint64_t)context->header.offset_data +
            ((uint64_t)context->header.blocks_allocated * (uint64_t)context->total_block_span));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    imgfmt_vdi_mark_modified(context);
    return imgfmt_vdi_sync(context);
}

img_status imgfmt_vdi_file_compact(img_file* file)
{
    imgfmt_vdi_file_context* context;
    uint32_t* reverse_block_map = NULL;
    uint32_t logical_block_index;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (context->header.image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
        return IMG_STATUS_UNSUPPORTED;
    }

    reverse_block_map = (uint32_t*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(uint32_t));
    if (reverse_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    status = imgfmt_vdi_build_reverse_block_map(context, reverse_block_map);
    if (status != IMG_STATUS_OK) {
        free(reverse_block_map);
        return status;
    }

    for (logical_block_index = 0U;
         logical_block_index < context->header.blocks_in_image;
         ++logical_block_index) {
        uint32_t block_entry = context->block_map[logical_block_index];
        int is_zero = 0;

        if (imgfmt_vdi_block_is_unallocated(block_entry)) {
            continue;
        }
        status = imgfmt_vdi_block_data_is_zero(context, block_entry, &is_zero);
        if (status != IMG_STATUS_OK) {
            free(reverse_block_map);
            return status;
        }
        if (!is_zero) {
            continue;
        }
        status = imgfmt_vdi_discard_block_with_reverse_map(
            context,
            logical_block_index,
            reverse_block_map);
        if (status != IMG_STATUS_OK) {
            free(reverse_block_map);
            return status;
        }
    }

    status = imgfmt_vdi_pack_allocated_entries(context, reverse_block_map);
    free(reverse_block_map);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = img_io_resize(
        context->host_io,
        (uint64_t)context->header.offset_data +
            ((uint64_t)context->header.blocks_allocated * (uint64_t)context->total_block_span));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    imgfmt_vdi_mark_modified(context);
    return imgfmt_vdi_sync(context);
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
        status = imgfmt_vdi_initialize_layout(context, options);
        if (status != IMG_STATUS_OK) {
            free(context->allocated_entries);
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
            free(context->allocated_entries);
            free(context->block_map);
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
