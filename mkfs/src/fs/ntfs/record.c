#include "record.h"

#include "../../common/util.h"

#include <string.h>

static uint16_t align_up_u16(uint16_t value, uint16_t alignment) {
    return (uint16_t)mkfs_align_up_u64((uint64_t)value, (uint64_t)alignment);
}

static uint8_t ascii_length(const char* text) {
    size_t length = (text != NULL) ? strlen(text) : 0U;

    return (length > 255U) ? 255U : (uint8_t)length;
}

static void write_ascii_utf16le(uint8_t* dst, const char* text) {
    uint8_t index;
    uint8_t length = ascii_length(text);

    for (index = 0U; index < length; ++index) {
        mkfs_store_le16(dst + ((size_t)index * 2U), (uint16_t)(uint8_t)text[index]);
    }
}

const char* ntfs_metadata_name_for_record(uint32_t record_number) {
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

uint16_t ntfs_sequence_number_for_record(uint32_t record_number) {
    return (record_number == 0U) ? 1U : (uint16_t)record_number;
}

uint64_t ntfs_file_reference_for_record(uint32_t record_number) {
    return ntfs_make_file_reference(record_number, ntfs_sequence_number_for_record(record_number));
}

int ntfs_is_extend_child_record(uint32_t record_number) {
    return (record_number >= 17U) && (record_number <= 19U);
}

int ntfs_is_reserved_gap_record(uint32_t record_number) {
    return record_number == 16U;
}

int ntfs_is_allocated_mft_record(uint32_t record_number) {
    return (record_number < 16U) || ntfs_is_extend_child_record(record_number);
}

int ntfs_is_view_index_record(uint32_t record_number) {
    return (record_number == 9U) || ntfs_is_extend_child_record(record_number);
}

uint32_t ntfs_standard_information_flags_for_record(uint32_t record_number) {
    uint32_t metadata_flags = NTFS_FILE_ATTRIBUTE_HIDDEN | NTFS_FILE_ATTRIBUTE_SYSTEM;

    if ((record_number == 5U) || (record_number == 11U)) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_DIRECTORY;
    }
    if (record_number == 9U) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    if (ntfs_is_extend_child_record(record_number)) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_ARCHIVE | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    return metadata_flags;
}

uint32_t ntfs_file_name_flags_for_record(uint32_t record_number) {
    uint32_t metadata_flags = NTFS_FILE_ATTRIBUTE_HIDDEN | NTFS_FILE_ATTRIBUTE_SYSTEM;

    if ((record_number == 5U) || (record_number == 11U)) {
        return metadata_flags | NTFS_FILE_NAME_FLAG_DIRECTORY;
    }
    if (record_number == 9U) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    if (ntfs_is_extend_child_record(record_number)) {
        return metadata_flags | NTFS_FILE_ATTRIBUTE_ARCHIVE | NTFS_FILE_ATTRIBUTE_VIEW_INDEX;
    }
    return metadata_flags;
}

mkfs_status ntfs_build_file_name_payload(
    uint64_t parent_reference,
    uint64_t timestamp_filetime,
    uint64_t allocated_size,
    uint64_t data_size,
    uint32_t file_attributes,
    const char* name,
    uint8_t* payload,
    size_t payload_capacity,
    size_t* payload_size) {
    uint8_t name_length = ascii_length(name);
    size_t required_size = 66U + ((size_t)name_length * 2U);

    if ((name == NULL) || (payload == NULL) || (payload_size == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (payload_capacity < required_size) {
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
    mkfs_store_le32(payload + 56U, file_attributes);
    mkfs_store_le32(payload + 60U, 0U);
    payload[64] = name_length;
    payload[65] = 3U;
    write_ascii_utf16le(payload + 66U, name);
    *payload_size = required_size;
    return MKFS_STATUS_OK;
}

static mkfs_status ensure_capacity(const ntfs_record_builder* builder, uint32_t bytes_needed) {
    if ((builder == NULL) || (builder->bytes == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((uint32_t)builder->attribute_offset + bytes_needed + 8U > builder->record_size) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    return MKFS_STATUS_OK;
}

static uint8_t unsigned_width_u64(uint64_t value) {
    uint8_t width = 1U;

    while ((width < 8U) && (value >= (1ULL << (width * 8U)))) {
        ++width;
    }
    return width;
}

static uint8_t signed_width_s64(int64_t value) {
    uint8_t width;

    for (width = 1U; width < 8U; ++width) {
        int bits = (int)width * 8;
        int64_t min_value = -(1LL << (bits - 1));
        int64_t max_value = (1LL << (bits - 1)) - 1LL;

        if ((value >= min_value) && (value <= max_value)) {
            return width;
        }
    }
    return 8U;
}

static void store_integer_le(uint8_t* dst, uint64_t value, uint8_t width) {
    uint8_t index;

    for (index = 0U; index < width; ++index) {
        dst[index] = (uint8_t)((value >> (index * 8U)) & 0xFFU);
    }
}

static uint32_t encode_single_run(uint8_t* dst, size_t capacity, uint64_t lcn, uint32_t cluster_count) {
    uint8_t length_width = unsigned_width_u64(cluster_count);
    uint8_t offset_width = signed_width_s64((int64_t)lcn);
    uint32_t total_size = 1U + (uint32_t)length_width + (uint32_t)offset_width + 1U;

    if ((dst == NULL) || (capacity < total_size) || (cluster_count == 0U)) {
        return 0U;
    }

    dst[0] = (uint8_t)((offset_width << 4U) | length_width);
    store_integer_le(dst + 1U, cluster_count, length_width);
    store_integer_le(dst + 1U + length_width, lcn, offset_width);
    dst[total_size - 1U] = 0U;
    return total_size;
}

void ntfs_apply_fixup(uint8_t* bytes, uint32_t length, uint32_t sector_size, uint16_t usa_offset, uint16_t usn) {
    uint32_t sector_index;
    uint32_t sector_count = length / sector_size;

    if ((bytes == NULL) || (sector_size == 0U) || ((length % sector_size) != 0U)) {
        return;
    }

    mkfs_store_le16(bytes + usa_offset, usn);
    for (sector_index = 0U; sector_index < sector_count; ++sector_index) {
        uint32_t tail_offset = ((sector_index + 1U) * sector_size) - 2U;
        uint16_t tail_value = (uint16_t)bytes[tail_offset] | ((uint16_t)bytes[tail_offset + 1U] << 8U);

        mkfs_store_le16(bytes + usa_offset + 2U + (sector_index * 2U), tail_value);
        mkfs_store_le16(bytes + tail_offset, usn);
    }
}

void ntfs_record_begin(
    ntfs_record_builder* builder,
    uint8_t* record_bytes,
    uint32_t record_size,
    uint32_t sector_size,
    uint32_t record_number,
    uint16_t sequence_number) {
    uint16_t usa_count = (uint16_t)(record_size / sector_size) + 1U;
    uint16_t attribute_offset = align_up_u16((uint16_t)(0x30U + (usa_count * 2U)), 8U);

    memset(record_bytes, 0, record_size);
    memcpy(record_bytes + 0U, "FILE", 4U);
    mkfs_store_le16(record_bytes + 4U, 0x30U);
    mkfs_store_le16(record_bytes + 6U, usa_count);
    mkfs_store_le64(record_bytes + 8U, 0U);
    mkfs_store_le16(record_bytes + 16U, sequence_number);
    mkfs_store_le16(record_bytes + 18U, 0U);
    mkfs_store_le16(record_bytes + 20U, attribute_offset);
    mkfs_store_le16(record_bytes + 22U, 0U);
    mkfs_store_le32(record_bytes + 24U, attribute_offset);
    mkfs_store_le32(record_bytes + 28U, record_size);
    mkfs_store_le64(record_bytes + 32U, 0U);
    mkfs_store_le16(record_bytes + 40U, 0U);
    mkfs_store_le16(record_bytes + 42U, 0U);
    mkfs_store_le32(record_bytes + 44U, record_number);

    builder->bytes = record_bytes;
    builder->record_size = record_size;
    builder->sector_size = sector_size;
    builder->attribute_offset = attribute_offset;
    builder->next_attribute_id = 0U;
    builder->record_number = record_number;
    builder->sequence_number = sequence_number;
}

mkfs_status ntfs_record_add_resident(
    ntfs_record_builder* builder,
    uint32_t attribute_type,
    const char* attribute_name,
    uint16_t attribute_flags,
    const void* data,
    uint32_t data_size) {
    uint8_t name_length = ascii_length(attribute_name);
    uint16_t name_offset = 24U;
    uint16_t value_offset = align_up_u16((uint16_t)(24U + ((uint16_t)name_length * 2U)), 8U);
    uint32_t attribute_length = (uint32_t)align_up_u16((uint16_t)(value_offset + (uint16_t)data_size), 8U);
    mkfs_status status = ensure_capacity(builder, attribute_length);
    uint8_t* attribute;

    if (status != MKFS_STATUS_OK) {
        return status;
    }

    attribute = builder->bytes + builder->attribute_offset;
    memset(attribute, 0, attribute_length);
    mkfs_store_le32(attribute + 0U, attribute_type);
    mkfs_store_le32(attribute + 4U, attribute_length);
    attribute[8] = 0U;
    attribute[9] = name_length;
    mkfs_store_le16(attribute + 10U, name_offset);
    mkfs_store_le16(attribute + 12U, attribute_flags);
    mkfs_store_le16(attribute + 14U, builder->next_attribute_id);
    mkfs_store_le32(attribute + 16U, data_size);
    mkfs_store_le16(attribute + 20U, value_offset);
    attribute[22] = (attribute_type == NTFS_ATTR_FILE_NAME) ? 1U : 0U;
    attribute[23] = 0U;

    if (name_length > 0U) {
        write_ascii_utf16le(attribute + name_offset, attribute_name);
    }
    if ((data_size > 0U) && (data != NULL)) {
        memcpy(attribute + value_offset, data, data_size);
    }

    builder->attribute_offset = (uint16_t)(builder->attribute_offset + attribute_length);
    ++builder->next_attribute_id;
    return MKFS_STATUS_OK;
}

mkfs_status ntfs_record_add_nonresident_single_run(
    ntfs_record_builder* builder,
    uint32_t attribute_type,
    const char* attribute_name,
    uint16_t attribute_flags,
    const ntfs_plan* plan,
    const ntfs_extent* extent) {
    uint8_t name_length;
    uint16_t name_offset;
    uint16_t run_offset;
    uint32_t attribute_length;
    uint8_t runlist[32];
    uint32_t runlist_size;
    mkfs_status status;
    uint8_t* attribute;

    if ((builder == NULL) || (plan == NULL) || (extent == NULL) || (extent->cluster_count == 0U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    name_length = ascii_length(attribute_name);
    name_offset = 64U;
    run_offset = align_up_u16((uint16_t)(64U + ((uint16_t)name_length * 2U)), 8U);
    runlist_size = encode_single_run(runlist, sizeof(runlist), extent->lcn, extent->cluster_count);
    if (runlist_size == 0U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    attribute_length = (uint32_t)align_up_u16((uint16_t)(run_offset + (uint16_t)runlist_size), 8U);
    status = ensure_capacity(builder, attribute_length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    attribute = builder->bytes + builder->attribute_offset;
    memset(attribute, 0, attribute_length);
    mkfs_store_le32(attribute + 0U, attribute_type);
    mkfs_store_le32(attribute + 4U, attribute_length);
    attribute[8] = 1U;
    attribute[9] = name_length;
    mkfs_store_le16(attribute + 10U, name_offset);
    mkfs_store_le16(attribute + 12U, attribute_flags);
    mkfs_store_le16(attribute + 14U, builder->next_attribute_id);
    mkfs_store_le64(attribute + 16U, 0U);
    mkfs_store_le64(attribute + 24U, (uint64_t)extent->cluster_count - 1ULL);
    mkfs_store_le16(attribute + 32U, run_offset);
    mkfs_store_le16(attribute + 34U, 0U);
    mkfs_store_le32(attribute + 36U, 0U);
    mkfs_store_le64(attribute + 40U, (uint64_t)extent->cluster_count * (uint64_t)plan->cluster_size);
    mkfs_store_le64(attribute + 48U, extent->data_size);
    mkfs_store_le64(attribute + 56U, extent->data_size);

    if (name_length > 0U) {
        write_ascii_utf16le(attribute + name_offset, attribute_name);
    }
    memcpy(attribute + run_offset, runlist, runlist_size);

    builder->attribute_offset = (uint16_t)(builder->attribute_offset + attribute_length);
    ++builder->next_attribute_id;
    return MKFS_STATUS_OK;
}

mkfs_status ntfs_record_add_standard_information(
    ntfs_record_builder* builder,
    uint64_t timestamp_filetime,
    uint32_t file_attributes) {
    uint8_t data[48];

    memset(data, 0, sizeof(data));
    mkfs_store_le64(data + 0U, timestamp_filetime);
    mkfs_store_le64(data + 8U, timestamp_filetime);
    mkfs_store_le64(data + 16U, timestamp_filetime);
    mkfs_store_le64(data + 24U, timestamp_filetime);
    mkfs_store_le32(data + 32U, file_attributes);
    return ntfs_record_add_resident(builder, NTFS_ATTR_STANDARD_INFORMATION, NULL, 0U, data, (uint32_t)sizeof(data));
}

mkfs_status ntfs_record_add_file_name(
    ntfs_record_builder* builder,
    uint64_t parent_reference,
    uint64_t timestamp_filetime,
    uint64_t allocated_size,
    uint64_t data_size,
    uint32_t file_attributes,
    const char* name) {
    uint8_t payload[576];
    size_t payload_size = 0U;
    mkfs_status status;

    status = ntfs_build_file_name_payload(
        parent_reference,
        timestamp_filetime,
        allocated_size,
        data_size,
        file_attributes,
        name,
        payload,
        sizeof(payload),
        &payload_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    return ntfs_record_add_resident(
        builder,
        NTFS_ATTR_FILE_NAME,
        NULL,
        0U,
        payload,
        (uint32_t)payload_size);
}

mkfs_status ntfs_record_add_volume_name(ntfs_record_builder* builder, const char* name) {
    uint8_t payload[512];
    uint8_t name_length = ascii_length(name);
    uint32_t payload_size = (uint32_t)name_length * 2U;

    memset(payload, 0, sizeof(payload));
    if (name_length > 0U) {
        write_ascii_utf16le(payload, name);
    }
    return ntfs_record_add_resident(builder, NTFS_ATTR_VOLUME_NAME, NULL, 0U, payload, payload_size);
}

mkfs_status ntfs_record_add_volume_information(
    ntfs_record_builder* builder,
    uint8_t major_version,
    uint8_t minor_version,
    uint16_t volume_flags) {
    uint8_t data[12];

    memset(data, 0, sizeof(data));
    data[8] = major_version;
    data[9] = minor_version;
    mkfs_store_le16(data + 10U, volume_flags);
    return ntfs_record_add_resident(builder, NTFS_ATTR_VOLUME_INFORMATION, NULL, 0U, data, (uint32_t)sizeof(data));
}

mkfs_status ntfs_build_empty_index_root(
    const ntfs_plan* plan,
    uint32_t indexed_attribute_type,
    uint32_t collation_rule,
    uint8_t* data,
    size_t data_capacity,
    size_t* data_size) {
    if ((plan == NULL) || (data == NULL) || (data_size == NULL) || (data_capacity < 48U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(data, 0, data_capacity);
    mkfs_store_le32(data + 0U, indexed_attribute_type);
    mkfs_store_le32(data + 4U, collation_rule);
    mkfs_store_le32(data + 8U, plan->index_size);
    data[12] = (uint8_t)(plan->index_size / plan->cluster_size);

    mkfs_store_le32(data + 16U, 16U);
    mkfs_store_le32(data + 20U, 32U);
    mkfs_store_le32(data + 24U, 32U);
    mkfs_store_le32(data + 28U, 0U);

    mkfs_store_le16(data + 40U, 16U);
    mkfs_store_le16(data + 42U, 0U);
    mkfs_store_le16(data + 44U, 0x0002U);
    mkfs_store_le16(data + 46U, 0U);

    *data_size = 48U;
    return MKFS_STATUS_OK;
}

void ntfs_record_end(
    ntfs_record_builder* builder,
    uint16_t record_flags,
    uint16_t link_count) {
    uint32_t used_size;
    uint16_t usn;

    if ((builder == NULL) || (builder->bytes == NULL) || ((uint32_t)builder->attribute_offset + 4U > builder->record_size)) {
        return;
    }

    mkfs_store_le32(builder->bytes + builder->attribute_offset, (uint32_t)NTFS_ATTR_END);
    used_size = (uint32_t)align_up_u16((uint16_t)(builder->attribute_offset + 4U), 8U);
    mkfs_store_le16(builder->bytes + 18U, link_count);
    mkfs_store_le16(builder->bytes + 22U, record_flags);
    mkfs_store_le32(builder->bytes + 24U, used_size);
    mkfs_store_le16(builder->bytes + 40U, builder->next_attribute_id);
    usn = (uint16_t)(0xA000U + builder->sequence_number);
    if (usn == 0U) {
        usn = 1U;
    }
    ntfs_apply_fixup(builder->bytes, builder->record_size, builder->sector_size, 0x30U, usn);
}
