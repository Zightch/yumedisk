#include "layout.h"
#include "util.h"

#include <string.h>

static mkfs_status build_gpt_layout(const mkfs_options* options, uint64_t file_size_bytes, mkfs_layout* layout) {
    uint64_t total_sectors = file_size_bytes / (uint64_t)options->sector_size;
    uint64_t primary_entries_lba;
    uint64_t primary_entries_end_lba;
    uint64_t backup_header_lba;
    uint64_t backup_entries_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint64_t partition_first_lba;
    uint64_t partition_last_exclusive_lba;

    layout->gpt_entry_count = 128U;
    layout->gpt_entry_size = 128U;
    layout->gpt_entry_sectors = (uint32_t)mkfs_align_up_u64(
        (uint64_t)layout->gpt_entry_count * (uint64_t)layout->gpt_entry_size,
        (uint64_t)options->sector_size
    ) / options->sector_size;

    if (total_sectors <= (2ULL + (2ULL * layout->gpt_entry_sectors))) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    primary_entries_lba = 2U;
    primary_entries_end_lba = primary_entries_lba + layout->gpt_entry_sectors - 1U;
    backup_header_lba = total_sectors - 1U;
    backup_entries_lba = backup_header_lba - layout->gpt_entry_sectors;
    first_usable_lba = primary_entries_end_lba + 1U;
    last_usable_lba = backup_entries_lba - 1U;

    partition_first_lba = mkfs_align_up_u64(first_usable_lba, options->align_sectors);
    partition_last_exclusive_lba = mkfs_align_down_u64(last_usable_lba + 1U, options->align_sectors);
    if (partition_last_exclusive_lba <= partition_first_lba) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->total_bytes = file_size_bytes;
    layout->total_sectors = total_sectors;
    layout->first_usable_lba = first_usable_lba;
    layout->last_usable_lba = last_usable_lba;
    layout->partition_first_lba = partition_first_lba;
    layout->partition_last_lba = partition_last_exclusive_lba - 1U;
    layout->partition_sector_count = layout->partition_last_lba - layout->partition_first_lba + 1U;
    layout->partition_offset_bytes = layout->partition_first_lba * (uint64_t)options->sector_size;
    layout->partition_size_bytes = layout->partition_sector_count * (uint64_t)options->sector_size;
    layout->gpt_primary_header_lba = 1U;
    layout->gpt_primary_entries_lba = primary_entries_lba;
    layout->gpt_backup_entries_lba = backup_entries_lba;
    layout->gpt_backup_header_lba = backup_header_lba;
    layout->gpt_entry_count = 128U;
    layout->gpt_entry_size = 128U;
    layout->gpt_entry_sectors = (uint32_t)((uint64_t)layout->gpt_entry_count * (uint64_t)layout->gpt_entry_size / (uint64_t)options->sector_size);
    return MKFS_STATUS_OK;
}

static mkfs_status build_mbr_layout(const mkfs_options* options, uint64_t file_size_bytes, mkfs_layout* layout) {
    uint64_t total_sectors = file_size_bytes / (uint64_t)options->sector_size;
    uint64_t partition_first_lba;
    uint64_t partition_last_exclusive_lba;

    if (total_sectors <= 1U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    partition_first_lba = mkfs_align_up_u64(1U, options->align_sectors);
    partition_last_exclusive_lba = mkfs_align_down_u64(total_sectors, options->align_sectors);
    if (partition_last_exclusive_lba <= partition_first_lba) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if ((partition_first_lba > 0xFFFFFFFFULL) || ((partition_last_exclusive_lba - partition_first_lba) > 0xFFFFFFFFULL)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->total_bytes = file_size_bytes;
    layout->total_sectors = total_sectors;
    layout->first_usable_lba = 1U;
    layout->last_usable_lba = total_sectors - 1U;
    layout->partition_first_lba = partition_first_lba;
    layout->partition_last_lba = partition_last_exclusive_lba - 1U;
    layout->partition_sector_count = layout->partition_last_lba - layout->partition_first_lba + 1U;
    layout->partition_offset_bytes = layout->partition_first_lba * (uint64_t)options->sector_size;
    layout->partition_size_bytes = layout->partition_sector_count * (uint64_t)options->sector_size;
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_build_layout(const mkfs_options* options, uint64_t file_size_bytes, mkfs_layout* layout) {
    if ((options == NULL) || (layout == NULL) || (file_size_bytes == 0U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((file_size_bytes % (uint64_t)options->sector_size) != 0U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (options->partition_kind == MKFS_PARTITION_GPT) {
        return build_gpt_layout(options, file_size_bytes, layout);
    }
    if (options->partition_kind == MKFS_PARTITION_MBR) {
        return build_mbr_layout(options, file_size_bytes, layout);
    }
    return MKFS_STATUS_INVALID_ARGUMENT;
}
