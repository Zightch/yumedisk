#include "ntfs_format_internal.h"

#include <string.h>

static void set_bitmap_bit(uint8_t* bitmap, uint64_t bit_index) {
    bitmap[bit_index / 8U] |= (uint8_t)(1U << (bit_index % 8U));
}

static void set_bitmap_range(uint8_t* bitmap, uint64_t start_bit, uint32_t bit_count) {
    uint32_t index;

    for (index = 0U; index < bit_count; ++index) {
        set_bitmap_bit(bitmap, start_bit + (uint64_t)index);
    }
}

mkfs_status ntfs_build_volume_bitmap(const ntfs_plan* plan, uint8_t* bitmap) {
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
    bitmap_bits = plan->volume_bitmap_size * 8ULL;
    if (bitmap_bits > plan->total_clusters) {
        set_bitmap_range(bitmap, plan->total_clusters, (uint32_t)(bitmap_bits - plan->total_clusters));
    }
    return MKFS_STATUS_OK;
}

mkfs_status ntfs_build_mft_bitmap(const ntfs_plan* plan, uint8_t* bitmap) {
    uint32_t record_number;

    if ((plan == NULL) || (bitmap == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(bitmap, 0, (size_t)plan->mft_bitmap_size);
    for (record_number = 0U; record_number < plan->used_mft_records; ++record_number) {
        if (ntfs_is_allocated_mft_record(record_number)) {
            ntfs_mark_mft_record_used(bitmap, record_number);
        }
    }
    return MKFS_STATUS_OK;
}

void ntfs_mark_mft_record_used(uint8_t* bitmap, uint32_t record_number) {
    bitmap[record_number / 8U] |= (uint8_t)(1U << (record_number % 8U));
}
