#include "backend.h"
#include "io.h"
#include "util.h"

#include <string.h>

typedef struct fat_plan {
    int fat_bits;
    uint8_t sectors_per_cluster;
    uint8_t number_of_fats;
    uint16_t reserved_sectors;
    uint16_t root_entry_count;
    uint32_t fat_sectors;
    uint32_t root_dir_sectors;
    uint32_t total_sectors;
    uint32_t cluster_count;
    uint32_t hidden_sectors;
    uint32_t data_first_sector;
} fat_plan;

static mkfs_status write_sector(
    mkfs_file* file,
    const mkfs_options* options,
    uint64_t sector_lba,
    const void* data) {
    return mkfs_file_write_at(file, sector_lba * (uint64_t)options->sector_size, data, options->sector_size);
}

static mkfs_status choose_fat_plan(
    const mkfs_options* options,
    const mkfs_layout* layout,
    int fat_bits,
    fat_plan* plan) {
    static const uint8_t candidate_sectors_per_cluster[] = { 1U, 2U, 4U, 8U, 16U, 32U, 64U, 128U };
    uint16_t root_entry_count = (fat_bits == 16) ? 512U : 0U;
    uint8_t number_of_fats = 2U;
    uint32_t total_sectors = (uint32_t)layout->partition_sector_count;
    uint32_t hidden_sectors = (uint32_t)layout->partition_first_lba;
    uint16_t base_reserved = (fat_bits == 16) ? 1U : 32U;
    size_t spc_index;

    if ((layout->partition_sector_count > 0xFFFFFFFFULL) || (layout->partition_first_lba > 0xFFFFFFFFULL)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    for (spc_index = 0U; spc_index < MKFS_ARRAY_COUNT(candidate_sectors_per_cluster); ++spc_index) {
        uint8_t sectors_per_cluster = candidate_sectors_per_cluster[spc_index];
        uint64_t cluster_bytes = (uint64_t)sectors_per_cluster * (uint64_t)options->sector_size;
        uint16_t reserved_sectors = base_reserved;
        uint32_t root_dir_sectors = (uint32_t)(((uint32_t)root_entry_count * 32U) + (options->sector_size - 1U)) / options->sector_size;
        uint32_t fat_sectors = 1U;
        uint32_t cluster_count = 0U;
        uint32_t data_first_sector = 0U;
        unsigned int guard;

        if (cluster_bytes > 32768ULL) {
            continue;
        }

        for (guard = 0U; guard < 64U; ++guard) {
            uint32_t data_sectors;
            uint32_t required_fat_sectors;
            uint32_t fat_entry_bytes = (fat_bits == 16) ? 2U : 4U;
            uint32_t aligned_reserved;

            if (total_sectors <= (uint32_t)reserved_sectors + root_dir_sectors) {
                break;
            }

            data_sectors = total_sectors - (uint32_t)reserved_sectors - root_dir_sectors - (number_of_fats * fat_sectors);
            cluster_count = data_sectors / sectors_per_cluster;
            required_fat_sectors = (uint32_t)mkfs_align_up_u64(
                ((uint64_t)cluster_count + 2ULL) * fat_entry_bytes,
                (uint64_t)options->sector_size
            ) / options->sector_size;

            if (required_fat_sectors != fat_sectors) {
                fat_sectors = required_fat_sectors;
                continue;
            }

            data_first_sector = (uint32_t)reserved_sectors + (number_of_fats * fat_sectors) + root_dir_sectors;
            aligned_reserved = reserved_sectors;
            if ((options->align_sectors > 1U) && ((data_first_sector % options->align_sectors) != 0U)) {
                aligned_reserved = reserved_sectors + (options->align_sectors - (data_first_sector % options->align_sectors));
                if (aligned_reserved > 0xFFFFU) {
                    break;
                }
            }
            if (aligned_reserved != reserved_sectors) {
                reserved_sectors = (uint16_t)aligned_reserved;
                fat_sectors = 1U;
                continue;
            }

            if (fat_bits == 16) {
                if ((cluster_count >= 4085U) && (cluster_count < 65525U)) {
                    memset(plan, 0, sizeof(*plan));
                    plan->fat_bits = fat_bits;
                    plan->sectors_per_cluster = sectors_per_cluster;
                    plan->number_of_fats = number_of_fats;
                    plan->reserved_sectors = reserved_sectors;
                    plan->root_entry_count = root_entry_count;
                    plan->fat_sectors = fat_sectors;
                    plan->root_dir_sectors = root_dir_sectors;
                    plan->total_sectors = total_sectors;
                    plan->cluster_count = cluster_count;
                    plan->hidden_sectors = hidden_sectors;
                    plan->data_first_sector = data_first_sector;
                    return MKFS_STATUS_OK;
                }
            } else {
                if (cluster_count >= 65525U) {
                    memset(plan, 0, sizeof(*plan));
                    plan->fat_bits = fat_bits;
                    plan->sectors_per_cluster = sectors_per_cluster;
                    plan->number_of_fats = number_of_fats;
                    plan->reserved_sectors = reserved_sectors;
                    plan->root_entry_count = root_entry_count;
                    plan->fat_sectors = fat_sectors;
                    plan->root_dir_sectors = root_dir_sectors;
                    plan->total_sectors = total_sectors;
                    plan->cluster_count = cluster_count;
                    plan->hidden_sectors = hidden_sectors;
                    plan->data_first_sector = data_first_sector;
                    return MKFS_STATUS_OK;
                }
            }

            break;
        }
    }

    return MKFS_STATUS_LAYOUT_ERROR;
}

static void build_common_boot_sector(
    const mkfs_options* options,
    const mkfs_layout* layout,
    const fat_plan* plan,
    uint8_t* sector) {
    memset(sector, 0, options->sector_size);
    sector[0] = 0xEBU;
    sector[1] = 0x3CU;
    sector[2] = 0x90U;
    memcpy(sector + 3U, "MSWIN4.1", 8U);
    mkfs_store_le16(sector + 11U, (uint16_t)options->sector_size);
    sector[13] = plan->sectors_per_cluster;
    mkfs_store_le16(sector + 14U, plan->reserved_sectors);
    sector[16] = plan->number_of_fats;
    mkfs_store_le16(sector + 17U, plan->root_entry_count);
    if (plan->total_sectors < 65536U) {
        mkfs_store_le16(sector + 19U, (uint16_t)plan->total_sectors);
    } else {
        mkfs_store_le16(sector + 19U, 0U);
        mkfs_store_le32(sector + 32U, plan->total_sectors);
    }
    sector[21] = 0xF8U;
    mkfs_store_le16(sector + 24U, 63U);
    mkfs_store_le16(sector + 26U, 255U);
    mkfs_store_le32(sector + 28U, plan->hidden_sectors);
    (void)layout;
}

static mkfs_status format_fat16(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout) {
    fat_plan plan;
    uint8_t sector[4096];
    uint64_t partition_lba = layout->partition_first_lba;
    uint64_t fat_region_lba;
    uint64_t root_dir_lba;
    uint64_t root_dir_bytes;
    mkfs_status status;
    uint8_t fat_head[4096];
    uint8_t zero_sector[4096];
    uint32_t fat_index;

    if (options->sector_size > sizeof(sector)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    status = choose_fat_plan(options, layout, 16, &plan);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    build_common_boot_sector(options, layout, &plan, sector);
    mkfs_store_le16(sector + 22U, (uint16_t)plan.fat_sectors);
    sector[36] = 0x80U;
    sector[38] = 0x29U;
    mkfs_store_le32(sector + 39U, mkfs_make_volume_serial());
    mkfs_set_ascii_field(sector + 43U, 11U, "NO NAME", ' ');
    memcpy(sector + 54U, "FAT16   ", 8U);
    sector[510] = 0x55U;
    sector[511] = 0xAAU;

    memset(zero_sector, 0, sizeof(zero_sector));
    memset(fat_head, 0, sizeof(fat_head));
    mkfs_store_le16(fat_head + 0U, 0xFFF8U);
    mkfs_store_le16(fat_head + 2U, 0xFFFFU);

    status = mkfs_file_zero_range(file, layout->partition_offset_bytes, (uint64_t)plan.data_first_sector * (uint64_t)options->sector_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(file, options, partition_lba, sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    fat_region_lba = partition_lba + plan.reserved_sectors;
    for (fat_index = 0U; fat_index < plan.number_of_fats; ++fat_index) {
        status = write_sector(file, options, fat_region_lba + ((uint64_t)fat_index * plan.fat_sectors), fat_head);
        if (status != MKFS_STATUS_OK) {
            return status;
        }
    }

    root_dir_lba = fat_region_lba + ((uint64_t)plan.number_of_fats * plan.fat_sectors);
    root_dir_bytes = (uint64_t)plan.root_dir_sectors * (uint64_t)options->sector_size;
    return mkfs_file_zero_range(file, root_dir_lba * (uint64_t)options->sector_size, root_dir_bytes);
}

static void build_fsinfo_sector(uint8_t* sector, uint32_t free_clusters) {
    memset(sector, 0, 4096U);
    mkfs_store_le32(sector + 0U, 0x41615252UL);
    mkfs_store_le32(sector + 484U, 0x61417272UL);
    mkfs_store_le32(sector + 488U, free_clusters);
    mkfs_store_le32(sector + 492U, 2U);
    sector[510] = 0x55U;
    sector[511] = 0xAAU;
}

static mkfs_status format_fat32(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout) {
    fat_plan plan;
    uint8_t boot_sector[4096];
    uint8_t fsinfo_sector[4096];
    uint8_t fat_head[4096];
    mkfs_status status;
    uint64_t partition_lba = layout->partition_first_lba;
    uint64_t fat_region_lba;
    uint32_t fat_index;
    uint64_t root_dir_offset;
    uint64_t root_dir_length;
    uint32_t free_clusters;

    if (options->sector_size > sizeof(boot_sector)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    status = choose_fat_plan(options, layout, 32, &plan);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    build_common_boot_sector(options, layout, &plan, boot_sector);
    mkfs_store_le16(boot_sector + 22U, 0U);
    mkfs_store_le32(boot_sector + 36U, plan.fat_sectors);
    mkfs_store_le16(boot_sector + 40U, 0U);
    mkfs_store_le16(boot_sector + 42U, 0U);
    mkfs_store_le32(boot_sector + 44U, 2U);
    mkfs_store_le16(boot_sector + 48U, 1U);
    mkfs_store_le16(boot_sector + 50U, 6U);
    boot_sector[64] = 0x80U;
    boot_sector[66] = 0x29U;
    mkfs_store_le32(boot_sector + 67U, mkfs_make_volume_serial());
    mkfs_set_ascii_field(boot_sector + 71U, 11U, "NO NAME", ' ');
    memcpy(boot_sector + 82U, "FAT32   ", 8U);
    boot_sector[510] = 0x55U;
    boot_sector[511] = 0xAAU;

    free_clusters = (plan.cluster_count > 0U) ? (plan.cluster_count - 1U) : 0U;
    build_fsinfo_sector(fsinfo_sector, free_clusters);

    memset(fat_head, 0, sizeof(fat_head));
    mkfs_store_le32(fat_head + 0U, 0x0FFFFFF8UL);
    mkfs_store_le32(fat_head + 4U, 0x0FFFFFFFUL);
    mkfs_store_le32(fat_head + 8U, 0x0FFFFFFFUL);

    status = mkfs_file_zero_range(file, layout->partition_offset_bytes, (uint64_t)plan.data_first_sector * (uint64_t)options->sector_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(file, options, partition_lba, boot_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(file, options, partition_lba + 1U, fsinfo_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(file, options, partition_lba + 6U, boot_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(file, options, partition_lba + 7U, fsinfo_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    fat_region_lba = partition_lba + plan.reserved_sectors;
    for (fat_index = 0U; fat_index < plan.number_of_fats; ++fat_index) {
        status = write_sector(file, options, fat_region_lba + ((uint64_t)fat_index * plan.fat_sectors), fat_head);
        if (status != MKFS_STATUS_OK) {
            return status;
        }
    }

    root_dir_offset = layout->partition_offset_bytes + ((uint64_t)plan.data_first_sector * (uint64_t)options->sector_size);
    root_dir_length = (uint64_t)plan.sectors_per_cluster * (uint64_t)options->sector_size;
    return mkfs_file_zero_range(file, root_dir_offset, root_dir_length);
}

mkfs_status mkfs_format_fat16(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout) {
    return format_fat16(file, options, layout);
}

mkfs_status mkfs_format_fat32(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout) {
    return format_fat32(file, options, layout);
}
