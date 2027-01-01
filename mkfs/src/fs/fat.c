#include "formatter.h"

#include "../common/util.h"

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
    byteio* volume_file,
    const mkfs_volume_geometry* volume,
    uint64_t sector_lba,
    const void* data) {
    return mkfs_status_from_byteio(
        byteio_write_at(
            volume_file,
            sector_lba * (uint64_t)volume->sector_size,
            data,
            volume->sector_size));
}

static mkfs_status choose_fat_plan(
    const mkfs_volume_geometry* volume,
    int fat_bits,
    fat_plan* plan) {
    static const uint8_t candidate_sectors_per_cluster[] = { 1U, 2U, 4U, 8U, 16U, 32U, 64U, 128U };
    uint16_t root_entry_count = (fat_bits == 16) ? 512U : 0U;
    uint8_t number_of_fats = 2U;
    uint32_t total_sectors = (uint32_t)volume->total_sectors;
    uint32_t hidden_sectors = (uint32_t)volume->start_lba;
    uint16_t base_reserved = (fat_bits == 16) ? 1U : 32U;
    size_t spc_index;

    if ((volume->total_sectors > 0xFFFFFFFFULL) || (volume->start_lba > 0xFFFFFFFFULL)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    for (spc_index = 0U; spc_index < MKFS_ARRAY_COUNT(candidate_sectors_per_cluster); ++spc_index) {
        uint8_t sectors_per_cluster = candidate_sectors_per_cluster[spc_index];
        uint64_t cluster_bytes = (uint64_t)sectors_per_cluster * (uint64_t)volume->sector_size;
        uint16_t reserved_sectors = base_reserved;
        uint32_t root_dir_sectors = (uint32_t)(((uint32_t)root_entry_count * 32U) + (volume->sector_size - 1U)) / volume->sector_size;
        uint32_t fat_sectors = 1U;
        uint32_t cluster_count = 0U;
        uint32_t data_first_sector = 0U;
        unsigned int guard;
        uint32_t fat_history[64];
        size_t fat_history_count = 0U;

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
                (uint64_t)volume->sector_size
            ) / volume->sector_size;

            if (required_fat_sectors != fat_sectors) {
                size_t history_index;
                int cycle_detected = 0;

                for (history_index = 0U; history_index < fat_history_count; ++history_index) {
                    if (fat_history[history_index] == required_fat_sectors) {
                        cycle_detected = 1;
                        break;
                    }
                }
                if (cycle_detected == 0) {
                    if (fat_history_count < MKFS_ARRAY_COUNT(fat_history)) {
                        fat_history[fat_history_count++] = fat_sectors;
                    }
                    fat_sectors = required_fat_sectors;
                    continue;
                }
                {
                    uint32_t resolved = (fat_sectors > required_fat_sectors)
                        ? fat_sectors
                        : required_fat_sectors;
                    uint32_t resolved_reserved = (uint32_t)reserved_sectors;

                    if (total_sectors <= resolved_reserved + root_dir_sectors) {
                        break;
                    }
                    if (resolved > ((total_sectors - resolved_reserved - root_dir_sectors) / number_of_fats)) {
                        break;
                    }
                    data_sectors = total_sectors - resolved_reserved - root_dir_sectors - (number_of_fats * resolved);
                    cluster_count = data_sectors / sectors_per_cluster;
                    required_fat_sectors = (uint32_t)mkfs_align_up_u64(
                        ((uint64_t)cluster_count + 2ULL) * fat_entry_bytes,
                        (uint64_t)volume->sector_size
                    ) / volume->sector_size;
                    if (required_fat_sectors > resolved) {
                        fat_sectors = required_fat_sectors;
                        continue;
                    }
                    fat_sectors = resolved;
                }
            }

            data_first_sector = (uint32_t)reserved_sectors + (number_of_fats * fat_sectors) + root_dir_sectors;
            aligned_reserved = reserved_sectors;
            if ((volume->align_sectors > 1U) && ((data_first_sector % volume->align_sectors) != 0U)) {
                aligned_reserved = reserved_sectors + (volume->align_sectors - (data_first_sector % volume->align_sectors));
                if (aligned_reserved > 0xFFFFU) {
                    break;
                }
            }
            if (aligned_reserved != reserved_sectors) {
                reserved_sectors = (uint16_t)aligned_reserved;
                fat_sectors = 1U;
                fat_history_count = 0U;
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
        }
    }

    return MKFS_STATUS_LAYOUT_ERROR;
}

static void build_common_boot_sector(
    const mkfs_volume_geometry* volume,
    const fat_plan* plan,
    uint8_t media_type,
    uint8_t* sector) {
    memset(sector, 0, volume->sector_size);
    sector[0] = 0xEBU;
    sector[1] = 0x3CU;
    sector[2] = 0x90U;
    memcpy(sector + 3U, "MSDOS5.0", 8U);
    mkfs_store_le16(sector + 11U, (uint16_t)volume->sector_size);
    sector[13] = plan->sectors_per_cluster;
    mkfs_store_le16(sector + 14U, plan->reserved_sectors);
    sector[16] = plan->number_of_fats;
    mkfs_store_le16(sector + 17U, plan->root_entry_count);
    if (plan->total_sectors < 0x10000U) {
        mkfs_store_le16(sector + 19U, (uint16_t)plan->total_sectors);
    } else {
        mkfs_store_le16(sector + 19U, 0U);
        mkfs_store_le32(sector + 32U, plan->total_sectors);
    }
    sector[21] = media_type;
    mkfs_store_le16(sector + 24U, 63U);
    mkfs_store_le16(sector + 26U, 255U);
    mkfs_store_le32(sector + 28U, plan->hidden_sectors);
    sector[510] = 0x55U;
    sector[511] = 0xAAU;
}

static mkfs_status format_fat16(byteio* volume_file, const mkfs_volume_geometry* volume) {
    fat_plan plan;
    uint8_t sector[4096];
    uint8_t fat_head[4096];
    uint64_t fat0_lba;
    uint64_t fat1_lba;
    uint64_t root_dir_lba;
    uint64_t root_dir_bytes;
    mkfs_status status;

    status = choose_fat_plan(volume, 16, &plan);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    build_common_boot_sector(volume, &plan, 0xF8U, sector);
    mkfs_store_le16(sector + 22U, (uint16_t)plan.fat_sectors);
    sector[36] = 0x80U;
    sector[38] = 0x29U;
    mkfs_store_le32(sector + 39U, mkfs_make_volume_serial());
    mkfs_set_ascii_field(sector + 43U, 11U, "NO NAME", ' ');
    memcpy(sector + 54U, "FAT16   ", 8U);

    memset(fat_head, 0, sizeof(fat_head));
    mkfs_store_le16(fat_head + 0U, 0xFFF8U);
    mkfs_store_le16(fat_head + 2U, 0xFFFFU);

    status = mkfs_status_from_byteio(byteio_fill_range(volume_file, 0U, (uint64_t)plan.data_first_sector * (uint64_t)volume->sector_size, 0U));
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = write_sector(volume_file, volume, 0U, sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    fat0_lba = plan.reserved_sectors;
    fat1_lba = fat0_lba + plan.fat_sectors;
    status = write_sector(volume_file, volume, fat0_lba, fat_head);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(volume_file, volume, fat1_lba, fat_head);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    root_dir_lba = fat1_lba + plan.fat_sectors;
    root_dir_bytes = (uint64_t)plan.root_dir_sectors * (uint64_t)volume->sector_size;
    return mkfs_status_from_byteio(byteio_fill_range(volume_file, root_dir_lba * (uint64_t)volume->sector_size, root_dir_bytes, 0U));
}

static void write_fsinfo_sector(const mkfs_volume_geometry* volume, uint32_t free_clusters, uint8_t* sector) {
    memset(sector, 0, volume->sector_size);
    mkfs_store_le32(sector + 0U, 0x41615252UL);
    mkfs_store_le32(sector + 484U, 0x61417272UL);
    mkfs_store_le32(sector + 488U, free_clusters);
    mkfs_store_le32(sector + 492U, 2U);
    sector[510] = 0x55U;
    sector[511] = 0xAAU;
}

static mkfs_status format_fat32(byteio* volume_file, const mkfs_volume_geometry* volume) {
    fat_plan plan;
    uint8_t boot_sector[4096];
    uint8_t info_sector[4096];
    uint8_t fat_head[4096];
    uint64_t fat0_lba;
    uint64_t fat1_lba;
    uint64_t root_dir_offset;
    uint64_t root_dir_length;
    mkfs_status status;

    status = choose_fat_plan(volume, 32, &plan);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    build_common_boot_sector(volume, &plan, 0xF8U, boot_sector);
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

    write_fsinfo_sector(volume, plan.cluster_count - 1U, info_sector);

    memset(fat_head, 0, sizeof(fat_head));
    mkfs_store_le32(fat_head + 0U, 0x0FFFFFF8UL);
    mkfs_store_le32(fat_head + 4U, 0x0FFFFFFFUL);
    mkfs_store_le32(fat_head + 8U, 0x0FFFFFFFUL);

    status = mkfs_status_from_byteio(byteio_fill_range(volume_file, 0U, (uint64_t)plan.data_first_sector * (uint64_t)volume->sector_size, 0U));
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = write_sector(volume_file, volume, 0U, boot_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(volume_file, volume, 1U, info_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(volume_file, volume, 6U, boot_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(volume_file, volume, 7U, info_sector);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    fat0_lba = plan.reserved_sectors;
    fat1_lba = fat0_lba + plan.fat_sectors;
    status = write_sector(volume_file, volume, fat0_lba, fat_head);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    status = write_sector(volume_file, volume, fat1_lba, fat_head);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    root_dir_offset = (uint64_t)plan.data_first_sector * (uint64_t)volume->sector_size;
    root_dir_length = (uint64_t)plan.sectors_per_cluster * (uint64_t)volume->sector_size;
    return mkfs_status_from_byteio(byteio_fill_range(volume_file, root_dir_offset, root_dir_length, 0U));
}

mkfs_status mkfs_format_fat16(byteio* volume_file, const mkfs_volume_geometry* volume) {
    return format_fat16(volume_file, volume);
}

mkfs_status mkfs_format_fat32(byteio* volume_file, const mkfs_volume_geometry* volume) {
    return format_fat32(volume_file, volume);
}
