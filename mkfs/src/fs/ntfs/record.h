#ifndef YUMEDISK_MKFS_NTFS_RECORD_H
#define YUMEDISK_MKFS_NTFS_RECORD_H

#include "ntfs.h"

typedef struct ntfs_record_builder {
    uint8_t* bytes;
    uint32_t record_size;
    uint32_t sector_size;
    uint16_t attribute_offset;
    uint16_t next_attribute_id;
    uint32_t record_number;
    uint16_t sequence_number;
} ntfs_record_builder;

const char* ntfs_metadata_name_for_record(uint32_t record_number);
uint16_t ntfs_sequence_number_for_record(uint32_t record_number);
uint64_t ntfs_file_reference_for_record(uint32_t record_number);
int ntfs_is_extend_child_record(uint32_t record_number);
int ntfs_is_reserved_gap_record(uint32_t record_number);
int ntfs_is_allocated_mft_record(uint32_t record_number);
int ntfs_is_view_index_record(uint32_t record_number);
uint32_t ntfs_standard_information_flags_for_record(uint32_t record_number);
uint32_t ntfs_file_name_flags_for_record(uint32_t record_number);
mkfs_status ntfs_build_file_name_payload(
    uint64_t parent_reference,
    uint64_t timestamp_filetime,
    uint64_t allocated_size,
    uint64_t data_size,
    uint32_t file_attributes,
    const char* name,
    uint8_t* payload,
    size_t payload_capacity,
    size_t* payload_size);

void ntfs_record_begin(
    ntfs_record_builder* builder,
    uint8_t* record_bytes,
    uint32_t record_size,
    uint32_t sector_size,
    uint32_t record_number,
    uint16_t sequence_number);
mkfs_status ntfs_record_add_standard_information(
    ntfs_record_builder* builder,
    uint64_t timestamp_filetime,
    uint32_t file_attributes);
mkfs_status ntfs_record_add_file_name(
    ntfs_record_builder* builder,
    uint64_t parent_reference,
    uint64_t timestamp_filetime,
    uint64_t allocated_size,
    uint64_t data_size,
    uint32_t file_attributes,
    const char* name);
mkfs_status ntfs_record_add_volume_name(ntfs_record_builder* builder, const char* name);
mkfs_status ntfs_record_add_volume_information(
    ntfs_record_builder* builder,
    uint8_t major_version,
    uint8_t minor_version,
    uint16_t volume_flags);
mkfs_status ntfs_record_add_resident(
    ntfs_record_builder* builder,
    uint32_t attribute_type,
    const char* attribute_name,
    uint16_t attribute_flags,
    const void* data,
    uint32_t data_size);
mkfs_status ntfs_record_add_nonresident_single_run(
    ntfs_record_builder* builder,
    uint32_t attribute_type,
    const char* attribute_name,
    uint16_t attribute_flags,
    const ntfs_plan* plan,
    const ntfs_extent* extent);
mkfs_status ntfs_build_empty_index_root(
    const ntfs_plan* plan,
    uint32_t indexed_attribute_type,
    uint32_t collation_rule,
    uint8_t* data,
    size_t data_capacity,
    size_t* data_size);
void ntfs_apply_fixup(uint8_t* bytes, uint32_t length, uint32_t sector_size, uint16_t usa_offset, uint16_t usn);
void ntfs_record_end(
    ntfs_record_builder* builder,
    uint16_t record_flags,
    uint16_t link_count);

#endif
