#include "ntfs_format_internal.h"

#include "../../common/util.h"

#include <string.h>

mkfs_status ntfs_build_root_index_root(uint8_t* data, size_t data_capacity, size_t* data_size) {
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

mkfs_status ntfs_build_extend_index_root(const ntfs_plan* plan, uint8_t* data, size_t data_capacity, size_t* data_size) {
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

        status = ntfs_build_file_name_payload(
            ntfs_file_reference_for_record(11U),
            plan->timestamp_filetime,
            0U,
            0U,
            ntfs_file_name_flags_for_record(record_number),
            ntfs_metadata_name_for_record(record_number),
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
            ntfs_file_reference_for_record(record_number),
            key,
            key_size
        );
        if (status != MKFS_STATUS_OK) {
            return status;
        }
    }

    return finish_resident_index_root(data, data_capacity, &entry_offset, data_size);
}

mkfs_status ntfs_build_quota_q_index_root(const ntfs_plan* plan, uint8_t* data, size_t data_capacity, size_t* data_size) {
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

mkfs_status ntfs_build_quota_o_index_root(const ntfs_plan* plan, uint8_t* data, size_t data_capacity, size_t* data_size) {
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
            allocated_size = ntfs_extent_allocated_size(plan, &plan->mft_extent);
            data_size = plan->mft_extent.data_size;
            break;
        case 1U:
            allocated_size = ntfs_extent_allocated_size(plan, &plan->mftmirr_extent);
            data_size = plan->mftmirr_extent.data_size;
            break;
        case 2U:
            allocated_size = ntfs_extent_allocated_size(plan, &plan->logfile_extent);
            data_size = plan->logfile_extent.data_size;
            break;
        case 4U:
            allocated_size = ntfs_extent_allocated_size(plan, &plan->attrdef_extent);
            data_size = plan->attrdef_extent.data_size;
            break;
        case 6U:
            allocated_size = ntfs_extent_allocated_size(plan, &plan->volume_bitmap_extent);
            data_size = plan->volume_bitmap_size;
            break;
        case 7U:
            allocated_size = ntfs_extent_allocated_size(plan, &plan->boot_extent);
            data_size = plan->boot_extent.data_size;
            break;
        case 10U:
            allocated_size = ntfs_extent_allocated_size(plan, &plan->upcase_extent);
            data_size = plan->upcase_extent.data_size;
            break;
        default:
            break;
        }

        status = ntfs_build_file_name_payload(
            ntfs_file_reference_for_record(5U),
            plan->timestamp_filetime,
            allocated_size,
            data_size,
            ntfs_file_name_flags_for_record(record_number),
            ntfs_metadata_name_for_record(record_number),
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
            ntfs_file_reference_for_record(record_number),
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

mkfs_status ntfs_write_root_index(
    byteio* volume_file,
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
    return ntfs_write_extent_contents(volume_file, plan, &plan->root_index_extent, buffer, plan->index_size);
}
