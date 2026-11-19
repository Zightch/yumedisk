#include "ntfs_format_internal.h"

#include "../../util.h"

#include <string.h>

static void build_boot_sector(
    const mkfs_options* options,
    const mkfs_volume_info* volume,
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
    mkfs_store_le32(sector + 28U, (uint32_t)volume->start_lba);
    sector[36] = 0x80U;
    sector[38] = 0x80U;
    mkfs_store_le64(sector + 40U, plan->total_sectors);
    mkfs_store_le64(sector + 48U, plan->mft_extent.lcn);
    mkfs_store_le64(sector + 56U, plan->mftmirr_extent.lcn);
    sector[64] = (uint8_t)plan->record_size_code;
    sector[68] = (uint8_t)plan->index_size_code;
    mkfs_store_le64(sector + 72U, plan->volume_serial);
    mkfs_store_le32(sector + 80U, 0U);
    sector[options->sector_size - 2U] = 0x55U;
    sector[options->sector_size - 1U] = 0xAAU;
}

mkfs_status ntfs_write_boot_regions(
    img_file* volume_file,
    const mkfs_options* options,
    const mkfs_volume_info* volume,
    const ntfs_plan* plan) {
    uint8_t sector[4096];
    mkfs_status status;

    if (options->sector_size > sizeof(sector)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    build_boot_sector(options, volume, plan, sector);

    status = img_file_fill_range(volume_file, 0U, plan->boot_extent.data_size, 0U);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = img_file_write_at(volume_file, 0U, sector, options->sector_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = img_file_fill_range(
        volume_file,
        ((volume->total_sectors - 1ULL) * (uint64_t)options->sector_size),
        (uint64_t)options->sector_size,
        0U
    );
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    return img_file_write_at(
        volume_file,
        ((volume->total_sectors - 1ULL) * (uint64_t)options->sector_size),
        sector,
        options->sector_size
    );
}
