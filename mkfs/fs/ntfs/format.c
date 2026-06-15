#include "ntfs.h"

#include "record.h"
#include "tables.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

static uint64_t extent_offset_bytes(const mkfs_layout* layout, const ntfs_plan* plan, const ntfs_extent* extent) {
    return layout->partition_offset_bytes + (extent->lcn * (uint64_t)plan->cluster_size);
}

static uint64_t extent_allocated_size(const ntfs_plan* plan, const ntfs_extent* extent) {
    return (uint64_t)extent->cluster_count * (uint64_t)plan->cluster_size;
}

static mkfs_status zero_extent(mkfs_media* media, const mkfs_layout* layout, const ntfs_plan* plan, const ntfs_extent* extent) {
    return mkfs_media_zero_range(
        media,
        extent_offset_bytes(layout, plan, extent),
        (uint64_t)extent->cluster_count * (uint64_t)plan->cluster_size
    );
}

static mkfs_status write_extent_contents(
    mkfs_media* media,
    const mkfs_layout* layout,
    const ntfs_plan* plan,
    const ntfs_extent* extent,
    const void* data,
    size_t data_size) {
    mkfs_status status = zero_extent(media, layout, plan, extent);

    if (status != MKFS_STATUS_OK) {
        return status;
    }
    if ((data == NULL) || (data_size == 0U)) {
        return MKFS_STATUS_OK;
    }
    return mkfs_media_write_at(media, extent_offset_bytes(layout, plan, extent), data, data_size);
}

static void set_bitmap_bit(uint8_t* bitmap, uint64_t bit_index) {
    bitmap[bit_index / 8U] |= (uint8_t)(1U << (bit_index % 8U));
}

static void set_bitmap_range(uint8_t* bitmap, uint64_t start_bit, uint32_t bit_count) {
    uint32_t index;

    for (index = 0U; index < bit_count; ++index) {
        set_bitmap_bit(bitmap, start_bit + (uint64_t)index);
    }
}

static void build_boot_sector(
    const mkfs_options* options,
    const mkfs_layout* layout,
    const ntfs_plan* plan,
    uint8_t* sector) {
    memset(sector, 0, options->sector_size);
    sector[0] = 0xEBU;
    sector[1] = 0x52U;
    sector[2] = 0x90U;
    memcpy(sector + 3U, "NTFS    ", 8U);
    mkfs_store_le16(sector + 11U, (uint16_t)plan->sector_size);
    sector[13] = (uint8_t)plan->sectors_per_cluster;
    mkfs_store_le16(sector + 14U, 0U);
    sector[21] = 0xF8U;
    mkfs_store_le16(sector + 24U, 63U);
    mkfs_store_le16(sector + 26U, 255U);
    mkfs_store_le32(sector + 28U, (uint32_t)layout->partition_first_lba);
    sector[36] = 0x80U;
    sector[38] = 0x80U;
    mkfs_store_le64(sector + 40U, layout->partition_sector_count);
    mkfs_store_le64(sector + 48U, plan->mft_extent.lcn);
    mkfs_store_le64(sector + 56U, plan->mftmirr_extent.lcn);
    sector[64] = (uint8_t)plan->record_size_code;
    sector[68] = (uint8_t)plan->index_size_code;
    mkfs_store_le64(sector + 72U, plan->volume_serial);
    mkfs_store_le32(sector + 80U, 0U);
    sector[options->sector_size - 2U] = 0x55U;
    sector[options->sector_size - 1U] = 0xAAU;
}

static mkfs_status write_boot_regions(
    mkfs_media* media,
    const mkfs_options* options,
    const mkfs_layout* layout,
    const ntfs_plan* plan) {
    uint8_t sector[4096];
    ntfs_extent backup_extent;
    mkfs_status status;

    if (options->sector_size > sizeof(sector)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    build_boot_sector(options, layout, plan, sector);

    status = mkfs_media_zero_range(media, layout->partition_offset_bytes, plan->boot_extent.data_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = mkfs_media_write_at(media, layout->partition_offset_bytes, sector, options->sector_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    backup_extent.lcn = plan->backup_boot_lcn;
    backup_extent.cluster_count = 1U;
    backup_extent.data_size = (uint64_t)plan->cluster_size;
    status = zero_extent(media, layout, plan, &backup_extent);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    return mkfs_media_write_at(
        media,
        layout->partition_offset_bytes + ((layout->partition_sector_count - 1ULL) * (uint64_t)options->sector_size),
        sector,
        options->sector_size
    );
}

static uint32_t bit_width_u64(uint64_t value) {
    uint32_t width = 0U;

    while (value != 0U) {
        value >>= 1U;
        ++width;
    }
    return (width == 0U) ? 1U : width;
}

static void build_logfile_restart_page(
    const mkfs_options* options,
    const ntfs_plan* plan,
    uint8_t* page,
    uint32_t page_size,
    uint16_t usn) {
    uint16_t usa_offset = 0x1EU;
    uint16_t usa_count = (uint16_t)(page_size / options->sector_size) + 1U;
    uint16_t restart_area_offset = (uint16_t)mkfs_align_up_u64((uint64_t)usa_offset + ((uint64_t)usa_count * 2ULL), 8U);
    uint16_t restart_area_length = 0x00E0U;
    uint16_t client_array_offset = 0x0040U;
    uint8_t* restart_area = page + restart_area_offset;
    uint8_t* client_record = restart_area + client_array_offset;
    uint32_t sequence_number_bits = 67U - bit_width_u64(plan->logfile_extent.data_size);

    memset(page, 0, page_size);
    memcpy(page + 0U, "RSTR", 4U);
    mkfs_store_le16(page + 4U, usa_offset);
    mkfs_store_le16(page + 6U, usa_count);
    mkfs_store_le64(page + 8U, 0U);
    mkfs_store_le32(page + 16U, page_size);
    mkfs_store_le32(page + 20U, page_size);
    mkfs_store_le16(page + 24U, restart_area_offset);
    mkfs_store_le16(page + 26U, 1U);
    mkfs_store_le16(page + 28U, 1U);

    mkfs_store_le64(restart_area + 0U, 0U);
    mkfs_store_le16(restart_area + 8U, 1U);
    mkfs_store_le16(restart_area + 10U, 0xFFFFU);
    mkfs_store_le16(restart_area + 12U, 0U);
    mkfs_store_le16(restart_area + 14U, 0x0002U);
    mkfs_store_le32(restart_area + 16U, sequence_number_bits);
    mkfs_store_le16(restart_area + 20U, restart_area_length);
    mkfs_store_le16(restart_area + 22U, client_array_offset);
    mkfs_store_le64(restart_area + 24U, plan->logfile_extent.data_size);
    mkfs_store_le32(restart_area + 32U, 0U);
    mkfs_store_le16(restart_area + 36U, 0x0030U);
    mkfs_store_le16(restart_area + 38U, 0x0040U);
    mkfs_store_le32(restart_area + 40U, 1U);

    mkfs_store_le64(client_record + 0U, 0U);
    mkfs_store_le64(client_record + 8U, 0U);
    mkfs_store_le16(client_record + 16U, 0xFFFFU);
    mkfs_store_le16(client_record + 18U, 0xFFFFU);
    mkfs_store_le16(client_record + 20U, 0U);
    mkfs_store_le32(client_record + 28U, 8U);
    mkfs_store_le16(client_record + 32U, (uint16_t)'N');
    mkfs_store_le16(client_record + 34U, (uint16_t)'T');
    mkfs_store_le16(client_record + 36U, (uint16_t)'F');
    mkfs_store_le16(client_record + 38U, (uint16_t)'S');

    ntfs_apply_fixup(page, page_size, options->sector_size, usa_offset, usn);
}

static mkfs_status write_logfile(
    mkfs_media* media,
    const mkfs_options* options,
    const mkfs_layout* layout,
    const ntfs_plan* plan) {
    uint32_t page_size = 4096U;
    uint8_t page[4096];
    uint64_t logfile_offset = extent_offset_bytes(layout, plan, &plan->logfile_extent);
    mkfs_status status;

    status = zero_extent(media, layout, plan, &plan->logfile_extent);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    if (plan->logfile_extent.data_size < (2ULL * (uint64_t)page_size)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    build_logfile_restart_page(options, plan, page, page_size, 0xB001U);
    status = mkfs_media_write_at(media, logfile_offset, page, page_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    build_logfile_restart_page(options, plan, page, page_size, 0xB002U);
    return mkfs_media_write_at(media, logfile_offset + (uint64_t)page_size, page, page_size);
}

static uint16_t sequence_number_for_record(uint32_t record_number) {
    return (record_number == 0U) ? 1U : (uint16_t)record_number;
}

static uint64_t file_reference_for_record(uint32_t record_number) {
    return ntfs_make_file_reference(record_number, sequence_number_for_record(record_number));
}

static int is_extend_child_record(uint32_t record_number) {
    return (record_number >= 17U) && (record_number <= 19U);
}

static int is_reserved_gap_record(uint32_t record_number) {
    return record_number == 16U;
}

static int is_allocated_mft_record(uint32_t record_number) {
    return (record_number < 16U) || is_extend_child_record(record_number);
}

static int is_view_index_record(uint32_t record_number) {
    return (record_number == 9U) || is_extend_child_record(record_number);
}

static const char* metadata_name_for_record(uint32_t record_number) {
    switch (record_number) {
    case 0U:
        return "$MFT";
    case 1U:
        return "$MFTMirr";
    case 2U:
        return "$LogFile";
    case 3U:
        return "$Volume";
    case 4U:
        return "$AttrDef";
    case 5U:
        return ".";
    case 6U:
        return "$Bitmap";
    case 7U:
        return "$Boot";
    case 8U:
        return "$BadClus";
    case 9U:
        return "$Secure";
    case 10U:
        return "$UpCase";
    case 11U:
        return "$Extend";
    case 17U:
        return "$ObjId";
    case 18U:
        return "$Reparse";
    case 19U:
        return "$Quota";
    default:
        return NULL;
    }
}

static uint32_t standard_information_flags_for_record(uint32_t record_number) {
    uint32_t metadata_flags = NTFS_FILE_ATTRIBUTE_HIDDEN | NTFS_FILE_ATTRIBUTE_SYSTEM;

    if ((record_number == 5U) || (record_number == 11U)) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_DIRECTORY;
    }
    if (record_number == 9U) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    if (is_extend_child_record(record_number)) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_ARCHIVE | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    return metadata_flags;
}

static uint32_t file_name_flags_for_record(uint32_t record_number) {
    uint32_t metadata_flags = NTFS_FILE_ATTRIBUTE_HIDDEN | NTFS_FILE_ATTRIBUTE_SYSTEM;

    if ((record_number == 5U) || (record_number == 11U)) {
        return metadata_flags | NTFS_FILE_NAME_FLAG_DIRECTORY;
    }
    if (record_number == 9U) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    if (is_extend_child_record(record_number)) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_ARCHIVE | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    return metadata_flags;
}

static mkfs_status build_file_name_payload(
    uint64_t parent_reference,
    uint64_t timestamp_filetime,
    uint64_t allocated_size,
    uint64_t data_size,
    uint32_t file_name_flags,
    const char* name,
    uint8_t* payload,
    size_t payload_capacity,
    size_t* payload_size) {
    size_t name_length;
    size_t index;

    if ((name == NULL) || (payload == NULL) || (payload_size == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    name_length = strlen(name);
    if ((name_length > 255U) || (payload_capacity < (66U + (name_length * 2U)))) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(payload, 0, payload_capacity);
    mkfs_store_le64(payload + 0U, parent_reference);
    mkfs_store_le64(payload + 8U, timestamp_filetime);
    mkfs_store_le64(payload + 16U, timestamp_filetime);
    mkfs_store_le64(payload + 24U, timestamp_filetime);
    mkfs_store_le64(payload + 32U, timestamp_filetime);
    mkfs_store_le64(payload + 40U, allocated_size);
    mkfs_store_le64(payload + 48U, data_size);
    mkfs_store_le32(payload + 56U, file_name_flags);
    payload[64] = (uint8_t)name_length;
    payload[65] = 3U;
    for (index = 0U; index < name_length; ++index) {
        mkfs_store_le16(payload + 66U + (index * 2U), (uint16_t)(uint8_t)name[index]);
    }
    *payload_size = 66U + (name_length * 2U);
    return MKFS_STATUS_OK;
}

static mkfs_status build_root_index_root(uint8_t* data, size_t data_capacity, size_t* data_size) {
    if ((data == NULL) || (data_size == NULL) || (data_capacity < 56U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(data, 0, data_capacity);
    mkfs_store_le32(data + 0U, NTFS_ATTR_FILE_NAME);
    mkfs_store_le32(data + 4U, NTFS_COLLATION_FILE_NAME);
    mkfs_store_le32(data + 8U, 4096U);
    data[12] = 1U;
    mkfs_store_le32(data + 16U, 16U);
    mkfs_store_le32(data + 20U, 40U);
    mkfs_store_le32(data + 24U, 40U);
    mkfs_store_le32(data + 28U, 1U);
    mkfs_store_le16(data + 40U, 24U);
    mkfs_store_le16(data + 42U, 0U);
    mkfs_store_le16(data + 44U, 0x0003U);
    mkfs_store_le16(data + 46U, 0U);
    mkfs_store_le64(data + 48U, 0U);
    *data_size = 56U;
    return MKFS_STATUS_OK;
}

static mkfs_status append_leaf_index_entry(
    uint8_t* buffer,
    size_t buffer_capacity,
    size_t* entry_offset,
    uint64_t file_reference,
    const uint8_t* key,
    size_t key_size) {
    size_t entry_length;

    if ((buffer == NULL) || (entry_offset == NULL) || (key == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    entry_length = mkfs_align_up_u64(16U + key_size, 8U);
    if ((*entry_offset + entry_length) > buffer_capacity) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    mkfs_store_le64(buffer + *entry_offset + 0U, file_reference);
    mkfs_store_le16(buffer + *entry_offset + 8U, (uint16_t)entry_length);
    mkfs_store_le16(buffer + *entry_offset + 10U, (uint16_t)key_size);
    mkfs_store_le16(buffer + *entry_offset + 12U, 0U);
    mkfs_store_le16(buffer + *entry_offset + 14U, 0U);
    memcpy(buffer + *entry_offset + 16U, key, key_size);
    *entry_offset += entry_length;
    return MKFS_STATUS_OK;
}

static mkfs_status append_view_index_entry(
    uint8_t* buffer,
    size_t buffer_capacity,
    size_t* entry_offset,
    const uint8_t* key,
    size_t key_size,
    const uint8_t* data,
    size_t data_size,
    size_t* entry_start_out) {
    size_t entry_start;
    size_t data_offset;
    size_t entry_length;

    if ((buffer == NULL) || (entry_offset == NULL) || (key == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    entry_start = *entry_offset;
    data_offset = 16U + key_size;
    entry_length = mkfs_align_up_u64(data_offset + data_size, 8U);
    if ((entry_start + entry_length) > buffer_capacity) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(buffer + entry_start, 0, entry_length);
    mkfs_store_le16(buffer + entry_start + 0U, (uint16_t)data_offset);
    mkfs_store_le16(buffer + entry_start + 2U, (uint16_t)data_size);
    mkfs_store_le16(buffer + entry_start + 8U, (uint16_t)entry_length);
    mkfs_store_le16(buffer + entry_start + 10U, (uint16_t)key_size);
    mkfs_store_le16(buffer + entry_start + 12U, 0U);
    mkfs_store_le16(buffer + entry_start + 14U, 0U);
    memcpy(buffer + entry_start + 16U, key, key_size);
    if ((data_size > 0U) && (data != NULL)) {
        memcpy(buffer + entry_start + data_offset, data, data_size);
    }
    *entry_offset += entry_length;
    if (entry_start_out != NULL) {
        *entry_start_out = entry_start;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status begin_resident_index_root(
    const ntfs_plan* plan,
    uint32_t indexed_attribute_type,
    uint32_t collation_rule,
    uint8_t* data,
    size_t data_capacity,
    size_t* entry_offset) {
    if ((plan == NULL) || (data == NULL) || (entry_offset == NULL) || (data_capacity < 48U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(data, 0, data_capacity);
    mkfs_store_le32(data + 0U, indexed_attribute_type);
    mkfs_store_le32(data + 4U, collation_rule);
    mkfs_store_le32(data + 8U, plan->index_size);
    data[12] = (uint8_t)(plan->index_size / plan->cluster_size);
    mkfs_store_le32(data + 16U, 16U);
    *entry_offset = 32U;
    return MKFS_STATUS_OK;
}

static mkfs_status finish_resident_index_root(
    uint8_t* data,
    size_t data_capacity,
    size_t* entry_offset,
    size_t* data_size) {
    size_t entry_start;

    if ((data == NULL) || (entry_offset == NULL) || (data_size == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    entry_start = *entry_offset;
    if ((entry_start + 16U) > data_capacity) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(data + entry_start, 0, 16U);
    mkfs_store_le16(data + entry_start + 8U, 16U);
    mkfs_store_le16(data + entry_start + 10U, 0U);
    mkfs_store_le16(data + entry_start + 12U, 0x0002U);
    mkfs_store_le16(data + entry_start + 14U, 0U);
    *entry_offset += 16U;

    mkfs_store_le32(data + 20U, (uint32_t)(*entry_offset - 16U));
    mkfs_store_le32(data + 24U, (uint32_t)(*entry_offset - 16U));
    mkfs_store_le32(data + 28U, 0U);
    *data_size = *entry_offset;
    return MKFS_STATUS_OK;
}

static void build_builtin_admin_sid(uint8_t* sid) {
    memset(sid, 0, 16U);
    sid[0] = 0x01U;
    sid[1] = 0x02U;
    sid[7] = 0x05U;
    mkfs_store_le32(sid + 8U, 0x20U);
    mkfs_store_le32(sid + 12U, 0x220U);
}

static mkfs_status build_extend_index_root(const ntfs_plan* plan, uint8_t* data, size_t data_capacity, size_t* data_size) {
    static const uint32_t EXTEND_ORDER[] = { 17U, 19U, 18U };
    size_t entry_offset = 0U;
    size_t index;
    mkfs_status status;

    status = begin_resident_index_root(plan, NTFS_ATTR_FILE_NAME, NTFS_COLLATION_FILE_NAME, data, data_capacity, &entry_offset);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    for (index = 0U; index < (sizeof(EXTEND_ORDER) / sizeof(EXTEND_ORDER[0])); ++index) {
        uint32_t record_number = EXTEND_ORDER[index];
        uint8_t key[128];
        size_t key_size = 0U;

        status = build_file_name_payload(
            file_reference_for_record(11U),
            plan->timestamp_filetime,
            0U,
            0U,
            file_name_flags_for_record(record_number),
            metadata_name_for_record(record_number),
            key,
            sizeof(key),
            &key_size
        );
        if (status != MKFS_STATUS_OK) {
            return status;
        }
        status = append_leaf_index_entry(
            data,
            data_capacity,
            &entry_offset,
            file_reference_for_record(record_number),
            key,
            key_size
        );
        if (status != MKFS_STATUS_OK) {
            return status;
        }
    }

    return finish_resident_index_root(data, data_capacity, &entry_offset, data_size);
}

static mkfs_status build_quota_q_index_root(const ntfs_plan* plan, uint8_t* data, size_t data_capacity, size_t* data_size) {
    uint8_t key[4];
    uint8_t quota_defaults[48];
    uint8_t quota_admins[64];
    size_t entry_offset = 0U;
    mkfs_status status;

    status = begin_resident_index_root(plan, 0U, NTFS_COLLATION_ULONG, data, data_capacity, &entry_offset);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    memset(quota_defaults, 0, sizeof(quota_defaults));
    mkfs_store_le32(quota_defaults + 0U, 0x02U);
    mkfs_store_le32(quota_defaults + 4U, 0x01U);
    mkfs_store_le64(quota_defaults + 8U, 0U);
    mkfs_store_le64(quota_defaults + 16U, plan->timestamp_filetime);
    mkfs_store_le64(quota_defaults + 24U, UINT64_MAX);
    mkfs_store_le64(quota_defaults + 32U, UINT64_MAX);
    mkfs_store_le64(quota_defaults + 40U, 0U);
    mkfs_store_le32(key, 0x01U);
    status = append_view_index_entry(data, data_capacity, &entry_offset, key, sizeof(key), quota_defaults, sizeof(quota_defaults), NULL);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    memset(quota_admins, 0, sizeof(quota_admins));
    mkfs_store_le32(quota_admins + 0U, 0x02U);
    mkfs_store_le32(quota_admins + 4U, 0x01U);
    mkfs_store_le64(quota_admins + 8U, 0U);
    mkfs_store_le64(quota_admins + 16U, plan->timestamp_filetime);
    mkfs_store_le64(quota_admins + 24U, UINT64_MAX);
    mkfs_store_le64(quota_admins + 32U, UINT64_MAX);
    mkfs_store_le64(quota_admins + 40U, 0U);
    build_builtin_admin_sid(quota_admins + 48U);
    mkfs_store_le32(key, 0x100U);
    status = append_view_index_entry(data, data_capacity, &entry_offset, key, sizeof(key), quota_admins, sizeof(quota_admins), NULL);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    return finish_resident_index_root(data, data_capacity, &entry_offset, data_size);
}

static mkfs_status build_quota_o_index_root(const ntfs_plan* plan, uint8_t* data, size_t data_capacity, size_t* data_size) {
    uint8_t sid[16];
    uint8_t owner_id[4];
    size_t entry_offset = 0U;
    size_t entry_start = 0U;
    mkfs_status status;

    status = begin_resident_index_root(plan, 0U, NTFS_COLLATION_SID, data, data_capacity, &entry_offset);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    build_builtin_admin_sid(sid);
    mkfs_store_le32(owner_id, 0x100U);
    status = append_view_index_entry(data, data_capacity, &entry_offset, sid, sizeof(sid), owner_id, sizeof(owner_id), &entry_start);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    mkfs_store_le32(data + entry_start + 36U, 32U);
    return finish_resident_index_root(data, data_capacity, &entry_offset, data_size);
}

static mkfs_status build_root_index_buffer(const ntfs_plan* plan, uint8_t* buffer, size_t buffer_capacity) {
    static const uint32_t ROOT_ORDER[] = { 4U, 8U, 6U, 7U, 11U, 2U, 0U, 1U, 9U, 10U, 3U, 5U };
    static const char* ROOT_NAMES[] = {
        "$MFT",
        "$MFTMirr",
        "$LogFile",
        "$Volume",
        "$AttrDef",
        ".",
        "$Bitmap",
        "$Boot",
        "$BadClus",
        "$Secure",
        "$UpCase",
        "$Extend"
    };
    size_t entry_offset = 24U + 64U;
    size_t index;
    uint8_t key[128];

    if ((plan == NULL) || (buffer == NULL) || (buffer_capacity < 4096U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(buffer, 0, buffer_capacity);
    memcpy(buffer + 0U, "INDX", 4U);
    mkfs_store_le16(buffer + 4U, 40U);
    mkfs_store_le16(buffer + 6U, (uint16_t)(4096U / plan->sector_size) + 1U);
    mkfs_store_le64(buffer + 16U, 0U);
    mkfs_store_le32(buffer + 24U, 64U);

    for (index = 0U; index < (sizeof(ROOT_ORDER) / sizeof(ROOT_ORDER[0])); ++index) {
        uint32_t record_number = ROOT_ORDER[index];
        uint64_t allocated_size = 0U;
        uint64_t data_size = 0U;
        size_t key_size = 0U;
        mkfs_status status;

        switch (record_number) {
        case 0U:
            allocated_size = extent_allocated_size(plan, &plan->mft_extent);
            data_size = plan->mft_extent.data_size;
            break;
        case 1U:
            allocated_size = extent_allocated_size(plan, &plan->mftmirr_extent);
            data_size = plan->mftmirr_extent.data_size;
            break;
        case 2U:
            allocated_size = extent_allocated_size(plan, &plan->logfile_extent);
            data_size = plan->logfile_extent.data_size;
            break;
        case 4U:
            allocated_size = extent_allocated_size(plan, &plan->attrdef_extent);
            data_size = plan->attrdef_extent.data_size;
            break;
        case 6U:
            allocated_size = extent_allocated_size(plan, &plan->volume_bitmap_extent);
            data_size = plan->volume_bitmap_size;
            break;
        case 7U:
            allocated_size = extent_allocated_size(plan, &plan->boot_extent);
            data_size = plan->boot_extent.data_size;
            break;
        case 10U:
            allocated_size = extent_allocated_size(plan, &plan->upcase_extent);
            data_size = plan->upcase_extent.data_size;
            break;
        default:
            break;
        }

        status = build_file_name_payload(
            file_reference_for_record(5U),
            plan->timestamp_filetime,
            allocated_size,
            data_size,
            file_name_flags_for_record(record_number),
            ROOT_NAMES[record_number],
            key,
            sizeof(key),
            &key_size
        );
        if (status != MKFS_STATUS_OK) {
            return status;
        }
        status = append_leaf_index_entry(
            buffer,
            buffer_capacity,
            &entry_offset,
            file_reference_for_record(record_number),
            key,
            key_size
        );
        if (status != MKFS_STATUS_OK) {
            return status;
        }
    }

    if ((entry_offset + 16U) > buffer_capacity) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    mkfs_store_le64(buffer + entry_offset + 0U, 0U);
    mkfs_store_le16(buffer + entry_offset + 8U, 16U);
    mkfs_store_le16(buffer + entry_offset + 10U, 0U);
    mkfs_store_le16(buffer + entry_offset + 12U, 0x0002U);
    mkfs_store_le16(buffer + entry_offset + 14U, 0U);
    entry_offset += 16U;

    mkfs_store_le32(buffer + 28U, (uint32_t)(entry_offset - 24U));
    mkfs_store_le32(buffer + 32U, 4096U - 24U);
    mkfs_store_le32(buffer + 36U, 0U);
    ntfs_apply_fixup(buffer, 4096U, plan->sector_size, 40U, 0xB100U);
    return MKFS_STATUS_OK;
}

static mkfs_status build_volume_bitmap(const ntfs_plan* plan, uint8_t* bitmap) {
    uint64_t bitmap_bits;

    if ((plan == NULL) || (bitmap == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(bitmap, 0, (size_t)plan->volume_bitmap_size);
    set_bitmap_range(bitmap, plan->boot_extent.lcn, plan->boot_extent.cluster_count);
    set_bitmap_range(bitmap, plan->mft_bitmap_extent.lcn, plan->mft_bitmap_extent.cluster_count);
    set_bitmap_range(bitmap, plan->mft_extent.lcn, plan->mft_extent.cluster_count);
    set_bitmap_range(bitmap, plan->mftmirr_extent.lcn, plan->mftmirr_extent.cluster_count);
    set_bitmap_range(bitmap, plan->logfile_extent.lcn, plan->logfile_extent.cluster_count);
    set_bitmap_range(bitmap, plan->attrdef_extent.lcn, plan->attrdef_extent.cluster_count);
    set_bitmap_range(bitmap, plan->volume_bitmap_extent.lcn, plan->volume_bitmap_extent.cluster_count);
    set_bitmap_range(bitmap, plan->upcase_extent.lcn, plan->upcase_extent.cluster_count);
    set_bitmap_range(bitmap, plan->root_index_extent.lcn, plan->root_index_extent.cluster_count);
    set_bitmap_bit(bitmap, plan->backup_boot_lcn);
    bitmap_bits = plan->volume_bitmap_size * 8ULL;
    if (bitmap_bits > plan->total_clusters) {
        set_bitmap_range(bitmap, plan->total_clusters, (uint32_t)(bitmap_bits - plan->total_clusters));
    }
    return MKFS_STATUS_OK;
}

static void mark_mft_record_used(uint8_t* bitmap, uint32_t record_number) {
    bitmap[record_number / 8U] |= (uint8_t)(1U << (record_number % 8U));
}

static mkfs_status build_mft_records(
    const ntfs_plan* plan,
    uint8_t** records_out,
    size_t* records_size_out) {
    uint8_t* records = NULL;
    uint8_t mft_bitmap[32];
    uint8_t root_index_root[64];
    uint8_t root_index_bitmap[8];
    uint8_t dir_index_root[512];
    uint8_t sdh_index_root[64];
    uint8_t sii_index_root[64];
    uint8_t quota_q_index_root[256];
    uint8_t quota_o_index_root[128];
    uint8_t objid_o_index_root[64];
    uint8_t reparse_r_index_root[64];
    size_t root_index_root_size = 0U;
    size_t dir_index_root_size = 0U;
    size_t sdh_index_root_size = 0U;
    size_t sii_index_root_size = 0U;
    size_t quota_q_index_root_size = 0U;
    size_t quota_o_index_root_size = 0U;
    size_t objid_o_index_root_size = 0U;
    size_t reparse_r_index_root_size = 0U;
    size_t root_sd_size = 0U;
    size_t metadata_sd_size = 0U;
    size_t root_txf_size = 0U;
    size_t upcase_info_size = 0U;
    uint64_t root_reference = file_reference_for_record(5U);
    uint64_t extend_reference = file_reference_for_record(11U);
    const uint8_t* root_sd = ntfs_root_security_descriptor(&root_sd_size);
    const uint8_t* metadata_sd = ntfs_metadata_security_descriptor(&metadata_sd_size);
    const uint8_t* root_txf_data = ntfs_root_txf_data(&root_txf_size);
    const uint8_t* upcase_info = ntfs_upcase_info(&upcase_info_size);
    uint32_t record_number;
    mkfs_status status;

    if ((plan == NULL) || (records_out == NULL) || (records_size_out == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    records = (uint8_t*)calloc(1U, (size_t)(plan->used_mft_records * plan->record_size));
    if (records == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }

    memset(mft_bitmap, 0, sizeof(mft_bitmap));
    for (record_number = 0U; record_number < plan->used_mft_records; ++record_number) {
        if (is_allocated_mft_record(record_number)) {
            mark_mft_record_used(mft_bitmap, record_number);
        }
    }

    memset(root_index_bitmap, 0, sizeof(root_index_bitmap));
    root_index_bitmap[0] = 0x01U;

    status = build_root_index_root(root_index_root, sizeof(root_index_root), &root_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = build_extend_index_root(plan, dir_index_root, sizeof(dir_index_root), &dir_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_SECURITY_HASH, sdh_index_root, sizeof(sdh_index_root), &sdh_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_ULONG, sii_index_root, sizeof(sii_index_root), &sii_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = build_quota_q_index_root(plan, quota_q_index_root, sizeof(quota_q_index_root), &quota_q_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = build_quota_o_index_root(plan, quota_o_index_root, sizeof(quota_o_index_root), &quota_o_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_ULONGS, objid_o_index_root, sizeof(objid_o_index_root), &objid_o_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_ULONGS, reparse_r_index_root, sizeof(reparse_r_index_root), &reparse_r_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }

    for (record_number = 0U; record_number < plan->used_mft_records; ++record_number) {
        ntfs_record_builder builder;
        uint8_t* record = records + ((size_t)record_number * (size_t)plan->record_size);
        const char* metadata_name = metadata_name_for_record(record_number);
        uint16_t record_flags = 0U;
        uint16_t link_count = 1U;
        uint16_t sequence_number = sequence_number_for_record(record_number);

        if (!is_allocated_mft_record(record_number) && !((record_number >= 12U) && (record_number <= 15U))) {
            continue;
        }
        if (is_allocated_mft_record(record_number)) {
            record_flags |= NTFS_RECORD_FLAG_IN_USE;
        }
        if ((record_number == 5U) || (record_number == 11U)) {
            record_flags |= NTFS_RECORD_FLAG_DIRECTORY;
        }
        if (is_view_index_record(record_number)) {
            record_flags |= NTFS_RECORD_FLAG_INDEX_PRESENT;
        }
        if (is_extend_child_record(record_number)) {
            record_flags |= NTFS_RECORD_FLAG_EXTENSION;
        }
        if (((record_number >= 12U) && (record_number <= 15U)) || is_reserved_gap_record(record_number)) {
            link_count = 0U;
        }

        ntfs_record_begin(&builder, record, plan->record_size, plan->sector_size, record_number, sequence_number);
        status = ntfs_record_add_standard_information(
            &builder,
            plan->timestamp_filetime,
            standard_information_flags_for_record(record_number)
        );
        if (status != MKFS_STATUS_OK) {
            free(records);
            return status;
        }

        switch (record_number) {
        case 0U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, extent_allocated_size(plan, &plan->mft_extent), plan->mft_extent.data_size, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->mft_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_BITMAP, NULL, 0U, plan, &plan->mft_bitmap_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_BITMAP, "$BITMAP", 0U, mft_bitmap, (uint32_t)plan->mft_bitmap_size);
            }
            break;
        case 1U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, extent_allocated_size(plan, &plan->mftmirr_extent), plan->mftmirr_extent.data_size, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->mftmirr_extent);
            }
            break;
        case 2U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, extent_allocated_size(plan, &plan->logfile_extent), plan->logfile_extent.data_size, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->logfile_extent);
            }
            break;
        case 3U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_volume_name(&builder, "");
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_volume_information(&builder, 3U, 1U, 0U);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, NULL, 0U, NULL, 0U);
            }
            break;
        case 4U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, extent_allocated_size(plan, &plan->attrdef_extent), plan->attrdef_extent.data_size, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->attrdef_extent);
            }
            break;
        case 5U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_SECURITY_DESCRIPTOR, NULL, 0U, root_sd, (uint32_t)root_sd_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$I30", 0U, root_index_root, (uint32_t)root_index_root_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_INDEX_ALLOCATION, "$I30", 0U, plan, &plan->root_index_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_BITMAP, "$I30", 0U, root_index_bitmap, (uint32_t)sizeof(root_index_bitmap));
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_LOGGED_UTILITY_STREAM, "$TXF_DATA", 0U, root_txf_data, (uint32_t)root_txf_size);
            }
            break;
        case 6U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, extent_allocated_size(plan, &plan->volume_bitmap_extent), plan->volume_bitmap_size, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->volume_bitmap_extent);
            }
            break;
        case 7U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, extent_allocated_size(plan, &plan->boot_extent), plan->boot_extent.data_size, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->boot_extent);
            }
            break;
        case 8U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, NULL, 0U, NULL, 0U);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, "$Bad", 0U, NULL, 0U);
            }
            break;
        case 9U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, "$SDS", 0U, NULL, 0U);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$SDH", 0U, sdh_index_root, (uint32_t)sdh_index_root_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$SII", 0U, sii_index_root, (uint32_t)sii_index_root_size);
            }
            break;
        case 10U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, extent_allocated_size(plan, &plan->upcase_extent), plan->upcase_extent.data_size, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->upcase_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, "$Info", 0U, upcase_info, (uint32_t)upcase_info_size);
            }
            break;
        case 11U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$I30", 0U, dir_index_root, (uint32_t)dir_index_root_size);
            }
            break;
        case 12U:
        case 13U:
        case 14U:
        case 15U:
            status = ntfs_record_add_resident(&builder, NTFS_ATTR_SECURITY_DESCRIPTOR, NULL, 0U, metadata_sd, (uint32_t)metadata_sd_size);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, NULL, 0U, NULL, 0U);
            }
            break;
        case 17U:
            status = ntfs_record_add_file_name(&builder, extend_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$O", 0U, objid_o_index_root, (uint32_t)objid_o_index_root_size);
            }
            break;
        case 18U:
            status = ntfs_record_add_file_name(&builder, extend_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$R", 0U, reparse_r_index_root, (uint32_t)reparse_r_index_root_size);
            }
            break;
        case 19U:
            status = ntfs_record_add_file_name(&builder, extend_reference, plan->timestamp_filetime, 0U, 0U, file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$O", 0U, quota_o_index_root, (uint32_t)quota_o_index_root_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$Q", 0U, quota_q_index_root, (uint32_t)quota_q_index_root_size);
            }
            break;
        default:
            break;
        }

        if (status != MKFS_STATUS_OK) {
            free(records);
            return status;
        }
        ntfs_record_end(&builder, record_flags, link_count);
    }

    *records_out = records;
    *records_size_out = (size_t)plan->used_mft_records * (size_t)plan->record_size;
    return MKFS_STATUS_OK;
}

static mkfs_status write_mft(
    mkfs_media* media,
    const mkfs_layout* layout,
    const ntfs_plan* plan) {
    uint8_t* records = NULL;
    size_t records_size = 0U;
    mkfs_status status = build_mft_records(plan, &records, &records_size);

    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = write_extent_contents(media, layout, plan, &plan->mft_extent, records, records_size);
    if (status == MKFS_STATUS_OK) {
        status = write_extent_contents(media, layout, plan, &plan->mftmirr_extent, records, (size_t)(4U * plan->record_size));
    }

    free(records);
    return status;
}

static mkfs_status write_root_index(
    mkfs_media* media,
    const mkfs_layout* layout,
    const ntfs_plan* plan) {
    uint8_t buffer[4096];
    mkfs_status status;

    if (plan->index_size > sizeof(buffer)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    status = build_root_index_buffer(plan, buffer, sizeof(buffer));
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return write_extent_contents(media, layout, plan, &plan->root_index_extent, buffer, plan->index_size);
}

mkfs_status ntfs_format_volume(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout) {
    ntfs_plan plan;
    uint8_t* attrdef_bytes = NULL;
    uint8_t* mft_bitmap_bytes = NULL;
    uint8_t* upcase_bytes = NULL;
    uint8_t* volume_bitmap = NULL;
    mkfs_status status;
    size_t attrdef_size;
    size_t upcase_size;

    if ((media == NULL) || (options == NULL) || (layout == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    status = ntfs_build_plan(options, layout, &plan);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    attrdef_bytes = (uint8_t*)calloc(1U, NTFS_ATTRDEF_TABLE_BYTES);
    mft_bitmap_bytes = (uint8_t*)calloc(1U, (size_t)plan.mft_bitmap_size);
    upcase_bytes = (uint8_t*)calloc(1U, NTFS_UPCASE_TABLE_BYTES);
    volume_bitmap = (uint8_t*)calloc(1U, (size_t)plan.volume_bitmap_size);
    if ((attrdef_bytes == NULL) || (mft_bitmap_bytes == NULL) || (upcase_bytes == NULL) || (volume_bitmap == NULL)) {
        free(attrdef_bytes);
        free(mft_bitmap_bytes);
        free(upcase_bytes);
        free(volume_bitmap);
        return MKFS_STATUS_NO_MEMORY;
    }

    attrdef_size = ntfs_build_attrdef_table(attrdef_bytes, NTFS_ATTRDEF_TABLE_BYTES);
    upcase_size = ntfs_build_upcase_table(upcase_bytes, NTFS_UPCASE_TABLE_BYTES);
    if ((attrdef_size == 0U) || (upcase_size == 0U)) {
        free(attrdef_bytes);
        free(mft_bitmap_bytes);
        free(upcase_bytes);
        free(volume_bitmap);
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(mft_bitmap_bytes, 0, (size_t)plan.mft_bitmap_size);
    {
        uint32_t record_number;
        for (record_number = 0U; record_number < plan.used_mft_records; ++record_number) {
            if (is_allocated_mft_record(record_number)) {
                mark_mft_record_used(mft_bitmap_bytes, record_number);
            }
        }
    }

    status = build_volume_bitmap(&plan, volume_bitmap);
    if (status != MKFS_STATUS_OK) {
        free(attrdef_bytes);
        free(mft_bitmap_bytes);
        free(upcase_bytes);
        free(volume_bitmap);
        return status;
    }

    status = write_boot_regions(media, options, layout, &plan);
    if (status == MKFS_STATUS_OK) {
        status = write_mft(media, layout, &plan);
    }
    if (status == MKFS_STATUS_OK) {
        status = write_root_index(media, layout, &plan);
    }
    if (status == MKFS_STATUS_OK) {
        status = write_extent_contents(media, layout, &plan, &plan.mft_bitmap_extent, mft_bitmap_bytes, (size_t)plan.mft_bitmap_size);
    }
    if (status == MKFS_STATUS_OK) {
        status = write_extent_contents(media, layout, &plan, &plan.volume_bitmap_extent, volume_bitmap, (size_t)plan.volume_bitmap_size);
    }
    if (status == MKFS_STATUS_OK) {
        status = write_logfile(media, options, layout, &plan);
    }
    if (status == MKFS_STATUS_OK) {
        status = write_extent_contents(media, layout, &plan, &plan.attrdef_extent, attrdef_bytes, attrdef_size);
    }
    if (status == MKFS_STATUS_OK) {
        status = write_extent_contents(media, layout, &plan, &plan.upcase_extent, upcase_bytes, upcase_size);
    }

    free(attrdef_bytes);
    free(mft_bitmap_bytes);
    free(upcase_bytes);
    free(volume_bitmap);
    return status;
}
