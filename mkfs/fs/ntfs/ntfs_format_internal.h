#ifndef YUMEDISK_MKFS_NTFS_FORMAT_INTERNAL_H
#define YUMEDISK_MKFS_NTFS_FORMAT_INTERNAL_H

#include "ntfs.h"
#include "record.h"

uint64_t ntfs_extent_offset_bytes(const ntfs_plan* plan, const ntfs_extent* extent);
uint64_t ntfs_extent_allocated_size(const ntfs_plan* plan, const ntfs_extent* extent);
mkfs_status ntfs_write_extent_contents(
    img_file* volume_file,
    const ntfs_plan* plan,
    const ntfs_extent* extent,
    const void* data,
    size_t data_size);

mkfs_status ntfs_write_boot_regions(
    img_file* volume_file,
    const mkfs_options* options,
    const mkfs_volume_info* volume,
    const ntfs_plan* plan);
mkfs_status ntfs_write_logfile(
    img_file* volume_file,
    const mkfs_options* options,
    const ntfs_plan* plan);
mkfs_status ntfs_write_mft(img_file* volume_file, const ntfs_plan* plan);
mkfs_status ntfs_write_root_index(img_file* volume_file, const ntfs_plan* plan);

mkfs_status ntfs_build_volume_bitmap(const ntfs_plan* plan, uint8_t* bitmap);
mkfs_status ntfs_build_mft_bitmap(const ntfs_plan* plan, uint8_t* bitmap);
void ntfs_mark_mft_record_used(uint8_t* bitmap, uint32_t record_number);

mkfs_status ntfs_build_root_index_root(uint8_t* data, size_t data_capacity, size_t* data_size);
mkfs_status ntfs_build_extend_index_root(
    const ntfs_plan* plan,
    uint8_t* data,
    size_t data_capacity,
    size_t* data_size);
mkfs_status ntfs_build_quota_q_index_root(
    const ntfs_plan* plan,
    uint8_t* data,
    size_t data_capacity,
    size_t* data_size);
mkfs_status ntfs_build_quota_o_index_root(
    const ntfs_plan* plan,
    uint8_t* data,
    size_t data_capacity,
    size_t* data_size);

#endif
