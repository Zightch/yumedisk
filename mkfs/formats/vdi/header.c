#include "internal.h"

#include "../common/file_ops.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
    #include <windows.h>
    #include <bcrypt.h>
#else
    #include <stdatomic.h>
    #include <unistd.h>
    #if defined(__linux__)
        #include <sys/random.h>
    #endif
#endif

void vdi_write_le32(unsigned char* data, uint32_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
}

void vdi_write_le64(unsigned char* data, uint64_t value)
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

uint32_t vdi_read_le32(const unsigned char* data)
{
    return ((uint32_t)data[0]) |
           ((uint32_t)data[1] << 8U) |
           ((uint32_t)data[2] << 16U) |
           ((uint32_t)data[3] << 24U);
}

uint64_t vdi_read_le64(const unsigned char* data)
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

int vdi_block_is_allocated(uint32_t block_entry)
{
    return block_entry < VDI_BLOCK_ZERO;
}

int vdi_block_is_free(uint32_t block_entry)
{
    return block_entry == VDI_BLOCK_FREE;
}

int vdi_block_is_zero(uint32_t block_entry)
{
    return block_entry == VDI_BLOCK_ZERO;
}

int vdi_block_entry_is_valid(uint32_t block_entry, uint32_t blocks_in_image)
{
    if (vdi_block_is_allocated(block_entry)) {
        return block_entry < blocks_in_image;
    }
    return vdi_block_is_free(block_entry) || vdi_block_is_zero(block_entry);
}

int vdi_is_supported_image_type(uint32_t image_type)
{
    return (image_type == VDI_IMAGE_TYPE_NORMAL) ||
           (image_type == VDI_IMAGE_TYPE_FIXED) ||
           (image_type == VDI_IMAGE_TYPE_DIFF);
}

int vdi_is_valid_block_geometry(uint32_t block_size, uint32_t block_extra)
{
    if ((block_size < VDI_BLOCK_SIZE_MIN) ||
        (block_size > VDI_BLOCK_SIZE_MAX) ||
        !vdi_is_power_of_two_u32(block_size)) {
        return 0;
    }
    if (block_extra != 0U) {
        if (!vdi_is_power_of_two_u32(block_extra) ||
            (block_extra > block_size)) {
            return 0;
        }
    }
    return 1;
}

void vdi_zero_uuid(unsigned char* uuid)
{
    if (uuid != NULL) {
        memset(uuid, 0, 16U);
    }
}

int vdi_uuid_is_zero(const unsigned char* uuid)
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

static int vdi_random_uuid_bytes(unsigned char* uuid)
{
#if defined(_WIN32)
    return BCryptGenRandom(NULL, uuid, 16U, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__linux__)
    return getrandom(uuid, 16U, 0) == 16;
#else
    FILE* source = fopen("/dev/urandom", "rb");
    if (source != NULL) {
        size_t count = fread(uuid, 1U, 16U, source);
        (void)fclose(source);
        return count == 16U;
    }
    return 0;
#endif
}

void vdi_uuid_generate(unsigned char* uuid)
{
    if (!vdi_random_uuid_bytes(uuid)) {
        /* 系统随机源不可用时也要区分同进程连续创建的父子盘。
         * 序号低位避开版本位，不能和时钟异或抵消。 */
#if defined(_WIN32)
        static volatile LONG64 counter = 0;
        uint64_t serial = (uint64_t)InterlockedIncrement64(&counter);
        uint32_t pid = GetCurrentProcessId();
#else
        static atomic_uint_fast64_t counter;
        uint64_t serial = atomic_fetch_add_explicit(&counter, 1U, memory_order_relaxed) + 1U;
        uint32_t pid = (uint32_t)getpid();
#endif
        vdi_write_le64(uuid, serial);
        vdi_write_le32(uuid + 8U, (uint32_t)time(NULL));
        vdi_write_le32(uuid + 12U, pid);
    }
    uuid[6] = (unsigned char)((uuid[6] & 0x0fU) | 0x40U);
    uuid[8] = (unsigned char)((uuid[8] & 0x3fU) | 0x80U);
}

void vdi_mark_modified(vdi_file_context* context)
{
    if (context == NULL) {
        return;
    }
    vdi_uuid_generate(context->header.uuid_modify);
}

static img_status vdi_decode_pre_header(
    const unsigned char* raw_pre_header,
    vdi_pre_header* pre_header)
{
    if ((raw_pre_header == NULL) || (pre_header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(pre_header, 0, sizeof(*pre_header));
    memcpy(pre_header->text, raw_pre_header, sizeof(pre_header->text));
    pre_header->signature = vdi_read_le32(raw_pre_header + VDI_PRE_HEADER_SIGNATURE_OFFSET);
    pre_header->version = vdi_read_le32(raw_pre_header + VDI_PRE_HEADER_VERSION_OFFSET);
    return IMG_STATUS_OK;
}

static img_status vdi_decode_header(
    const unsigned char* raw_header,
    vdi_header* header)
{
    if ((raw_header == NULL) || (header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(header, 0, sizeof(*header));
    header->header_size = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_HEADER_SIZE);
    header->image_type = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_IMAGE_TYPE);
    header->image_flags = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_IMAGE_FLAGS);
    memcpy(header->description, raw_header + VDI_HEADER_OFFSET_DESCRIPTION, sizeof(header->description));
    header->offset_bmap = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_OFFSET_BMAP);
    header->offset_data = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_OFFSET_DATA);
    header->cylinders = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_CYLINDERS);
    header->heads = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_HEADS);
    header->sectors = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_SECTORS);
    header->sector_size = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_SECTOR_SIZE);
    header->unused1 = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_UNUSED1);
    header->disk_size = vdi_read_le64(raw_header + VDI_HEADER_OFFSET_DISK_SIZE);
    header->block_size = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_BLOCK_SIZE);
    header->block_extra = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_BLOCK_EXTRA);
    header->blocks_in_image = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE);
    header->blocks_allocated = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_BLOCKS_ALLOCATED);
    memcpy(header->uuid_create, raw_header + VDI_HEADER_OFFSET_UUID_CREATE, sizeof(header->uuid_create));
    memcpy(header->uuid_modify, raw_header + VDI_HEADER_OFFSET_UUID_MODIFY, sizeof(header->uuid_modify));
    memcpy(header->uuid_linkage, raw_header + VDI_HEADER_OFFSET_UUID_LINKAGE, sizeof(header->uuid_linkage));
    memcpy(header->uuid_parent_modify, raw_header + VDI_HEADER_OFFSET_UUID_PARENT_MODIFY, sizeof(header->uuid_parent_modify));
    header->lchs_cylinders = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_LCHS_CYLINDERS);
    header->lchs_heads = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_LCHS_HEADS);
    header->lchs_sectors = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_LCHS_SECTORS);
    header->lchs_sector_size = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_LCHS_SECTOR_SIZE);
    return IMG_STATUS_OK;
}

static img_status vdi_validate_pre_header(const vdi_pre_header* pre_header)
{
    if (pre_header == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (pre_header->signature != VDI_SIGNATURE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (pre_header->version != VDI_VERSION_UINT32) {
        return IMG_STATUS_UNSUPPORTED;
    }
    return IMG_STATUS_OK;
}

/*
 * Read the pre-header and the fixed-size part of the header.  VDI 1.1 uses a
 * 384 byte header without the LCHS fields; VDI 1.1+ extends it to 400 bytes.
 * The caller validates the layout fields separately.
 */
static img_status vdi_read_raw_header(
    vdi_host* host,
    vdi_pre_header* pre_header,
    vdi_header* header)
{
    unsigned char raw_pre_header[VDI_PRE_HEADER_SIZE];
    unsigned char raw_header[VDI_HEADER_SIZE_UINT32];
    unsigned char raw_header_size[4];
    uint32_t header_size;
    img_status status;

    if ((host == NULL) || (pre_header == NULL) || (header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (host->size_bytes < (uint64_t)VDI_PRE_HEADER_SIZE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = vdi_host_read_at(host, 0U, raw_pre_header, sizeof(raw_pre_header));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_decode_pre_header(raw_pre_header, pre_header);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_validate_pre_header(pre_header);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (host->size_bytes < ((uint64_t)VDI_PRE_HEADER_SIZE + sizeof(raw_header_size))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vdi_host_read_at(
        host,
        VDI_PRE_HEADER_SIZE,
        raw_header_size,
        sizeof(raw_header_size));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    header_size = vdi_read_le32(raw_header_size);
    if ((header_size != VDI_HEADER_SIZE_LEGACY) &&
        (header_size != VDI_HEADER_SIZE_UINT32)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (host->size_bytes < ((uint64_t)VDI_PRE_HEADER_SIZE + (uint64_t)header_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(raw_header, 0, sizeof(raw_header));
    status = vdi_host_read_at(
        host,
        VDI_PRE_HEADER_SIZE,
        raw_header,
        (size_t)header_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_decode_header(raw_header, header);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return IMG_STATUS_OK;
}

static img_status vdi_validate_header(
    const vdi_header* header,
    uint64_t host_size_bytes,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes,
    uint32_t* total_block_span)
{
    uint32_t expected_blocks;
    uint64_t data_end;
    uint64_t count;
    uint32_t span;
    img_status status;

    if ((header == NULL) ||
        (block_map_bytes == NULL) ||
        (block_map_padded_bytes == NULL) ||
        (total_block_span == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!vdi_is_supported_image_type(header->image_type)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (header->sector_size != VDI_SECTOR_SIZE) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((header->lchs_sector_size != 0U) &&
        (header->lchs_sector_size != VDI_SECTOR_SIZE)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((header->disk_size == 0U) ||
        ((header->disk_size % VDI_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!vdi_is_valid_block_geometry(header->block_size, header->block_extra)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    span = header->block_size + header->block_extra;

    status = vdi_compute_block_map_geometry(
        header->disk_size,
        header->block_size,
        &expected_blocks,
        block_map_bytes,
        block_map_padded_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (header->blocks_in_image != expected_blocks) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (header->blocks_allocated > header->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header->image_type == VDI_IMAGE_TYPE_FIXED) &&
        (header->blocks_allocated != header->blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *total_block_span = span;

    if (header->offset_bmap < (VDI_PRE_HEADER_SIZE + header->header_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header->offset_bmap % VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((header->offset_data % VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((uint64_t)header->offset_bmap + (uint64_t)(*block_map_bytes) >
        (uint64_t)header->offset_data) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((uint64_t)header->offset_data > host_size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (header->image_type == VDI_IMAGE_TYPE_FIXED) {
        count = header->blocks_in_image;
    } else {
        count = header->blocks_allocated;
    }
    if (count > ((UINT64_MAX - (uint64_t)header->offset_data) / (uint64_t)span)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    data_end = (uint64_t)header->offset_data + (count * (uint64_t)span);
    if (data_end > host_size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    return IMG_STATUS_OK;
}

img_status vdi_load_header(vdi_host* host, vdi_file_context* context)
{
    img_status status;

    if ((host == NULL) || (context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = vdi_read_raw_header(host, &context->pre_header, &context->header);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_validate_header(
        &context->header,
        host->size_bytes,
        &context->block_map_bytes,
        &context->block_map_padded_bytes,
        &context->total_block_span);
}

img_status vdi_read_header_file(const char* path, vdi_header* header)
{
    FILE* stream;
    vdi_host host;
    vdi_pre_header pre_header;
    img_status status;

    if ((path == NULL) || (header == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = mkfs_open_existing(path, 1, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (mkfs_file_size(stream, &host.size_bytes) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    host.stream = stream;
    host.read_only = 1;
    status = vdi_read_raw_header(&host, &pre_header, header);
    (void)fclose(stream);
    return status;
}

img_status vdi_read_block_map_host(
    const vdi_host* host,
    uint32_t offset_bmap,
    uint32_t blocks_in_image,
    uint32_t** block_map_out)
{
    unsigned char buffer[64U * 1024U];
    uint32_t* block_map;
    uint32_t index;
    uint64_t offset;
    img_status status;

    if ((host == NULL) || (block_map_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *block_map_out = NULL;
    if (blocks_in_image == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    block_map = (uint32_t*)calloc(
        (size_t)blocks_in_image,
        sizeof(uint32_t));
    if (block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    index = 0U;
    offset = (uint64_t)offset_bmap;
    while (index < blocks_in_image) {
        uint32_t entries = blocks_in_image - index;
        size_t bytes;
        uint32_t entry_index;

        if (entries > (uint32_t)(sizeof(buffer) / sizeof(uint32_t))) {
            entries = (uint32_t)(sizeof(buffer) / sizeof(uint32_t));
        }
        bytes = (size_t)entries * sizeof(uint32_t);
        status = vdi_host_read_at(host, offset, buffer, bytes);
        if (status != IMG_STATUS_OK) {
            free(block_map);
            return status;
        }
        for (entry_index = 0U; entry_index < entries; ++entry_index) {
            block_map[index + entry_index] = vdi_read_le32(
                buffer + ((size_t)entry_index * sizeof(uint32_t)));
        }
        index += entries;
        offset += (uint64_t)bytes;
    }

    *block_map_out = block_map;
    return IMG_STATUS_OK;
}

void vdi_encode_block_map(
    unsigned char* raw_map,
    const uint32_t* block_map,
    uint32_t blocks_in_image,
    uint32_t block_map_padded_bytes)
{
    uint32_t index;

    memset(raw_map, 0, block_map_padded_bytes);
    for (index = 0U; index < blocks_in_image; ++index) {
        vdi_write_le32(
            raw_map + ((size_t)index * sizeof(uint32_t)),
            block_map[index]);
    }
}

img_status vdi_load_block_map_raw(vdi_host* host, vdi_file_context* context)
{
    if ((host == NULL) || (context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return vdi_read_block_map_host(
        host,
        context->header.offset_bmap,
        context->header.blocks_in_image,
        &context->block_map);
}

img_status vdi_load_block_map(vdi_host* host, vdi_file_context* context)
{
    img_status status;

    status = vdi_load_block_map_raw(host, context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_rebuild_allocation_state(context);
}

img_status vdi_store_pre_header(vdi_file_context* context)
{
    unsigned char raw_pre_header[VDI_PRE_HEADER_SIZE];

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(raw_pre_header, 0, sizeof(raw_pre_header));
    memcpy(raw_pre_header, context->pre_header.text, sizeof(context->pre_header.text));
    vdi_write_le32(raw_pre_header + VDI_PRE_HEADER_SIGNATURE_OFFSET, context->pre_header.signature);
    vdi_write_le32(raw_pre_header + VDI_PRE_HEADER_VERSION_OFFSET, context->pre_header.version);
    return vdi_host_write_at(&context->host, 0U, raw_pre_header, sizeof(raw_pre_header));
}

img_status vdi_store_header(vdi_file_context* context)
{
    unsigned char raw_header[VDI_HEADER_SIZE_UINT32];
    uint32_t header_size;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    header_size = context->header.header_size;
    if ((header_size != VDI_HEADER_SIZE_LEGACY) &&
        (header_size != VDI_HEADER_SIZE_UINT32)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(raw_header, 0, sizeof(raw_header));
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_HEADER_SIZE, context->header.header_size);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_IMAGE_TYPE, context->header.image_type);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_IMAGE_FLAGS, context->header.image_flags);
    memcpy(raw_header + VDI_HEADER_OFFSET_DESCRIPTION, context->header.description, sizeof(context->header.description));
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_OFFSET_BMAP, context->header.offset_bmap);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_OFFSET_DATA, context->header.offset_data);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_CYLINDERS, context->header.cylinders);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_HEADS, context->header.heads);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_SECTORS, context->header.sectors);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_SECTOR_SIZE, context->header.sector_size);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_UNUSED1, context->header.unused1);
    vdi_write_le64(raw_header + VDI_HEADER_OFFSET_DISK_SIZE, context->header.disk_size);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_BLOCK_SIZE, context->header.block_size);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_BLOCK_EXTRA, context->header.block_extra);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE, context->header.blocks_in_image);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_BLOCKS_ALLOCATED, context->header.blocks_allocated);
    memcpy(raw_header + VDI_HEADER_OFFSET_UUID_CREATE, context->header.uuid_create, sizeof(context->header.uuid_create));
    memcpy(raw_header + VDI_HEADER_OFFSET_UUID_MODIFY, context->header.uuid_modify, sizeof(context->header.uuid_modify));
    memcpy(raw_header + VDI_HEADER_OFFSET_UUID_LINKAGE, context->header.uuid_linkage, sizeof(context->header.uuid_linkage));
    memcpy(raw_header + VDI_HEADER_OFFSET_UUID_PARENT_MODIFY, context->header.uuid_parent_modify, sizeof(context->header.uuid_parent_modify));
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_LCHS_CYLINDERS, context->header.lchs_cylinders);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_LCHS_HEADS, context->header.lchs_heads);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_LCHS_SECTORS, context->header.lchs_sectors);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_LCHS_SECTOR_SIZE, context->header.lchs_sector_size);
    return vdi_host_write_at(
        &context->host,
        VDI_PRE_HEADER_SIZE,
        raw_header,
        (size_t)header_size);
}

img_status vdi_store_block_map(vdi_file_context* context)
{
    unsigned char* raw_block_map;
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
    vdi_encode_block_map(
        raw_block_map,
        context->block_map,
        context->header.blocks_in_image,
        context->block_map_padded_bytes);

    status = vdi_host_write_at(
        &context->host,
        context->header.offset_bmap,
        raw_block_map,
        context->block_map_padded_bytes);
    free(raw_block_map);
    return status;
}

img_status vdi_sync(vdi_file_context* context)
{
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = vdi_store_pre_header(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_store_header(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_store_block_map(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_host_flush(&context->host);
}
