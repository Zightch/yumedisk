#include "formatter.h"

#include "util.h"

#include <stdlib.h>
#include <string.h>

typedef struct exfat_plan {
    uint8_t bytes_per_sector_shift;
    uint8_t sectors_per_cluster_shift;
    uint32_t sectors_per_cluster;
    uint32_t fat_offset;
    uint32_t fat_length;
    uint32_t cluster_heap_offset;
    uint32_t cluster_count;
    uint32_t bitmap_first_cluster;
    uint32_t bitmap_cluster_count;
    uint32_t upcase_first_cluster;
    uint32_t upcase_cluster_count;
    uint32_t root_first_cluster;
    uint32_t used_cluster_count;
    uint32_t percent_in_use;
    uint64_t bitmap_length_bytes;
    uint64_t upcase_length_bytes;
} exfat_plan;

static uint32_t exfat_boot_checksum(const uint8_t* sectors, uint16_t bytes_per_sector) {
    uint32_t checksum = 0U;
    uint32_t number_of_bytes = (uint32_t)bytes_per_sector * 11U;
    uint32_t index;

    for (index = 0U; index < number_of_bytes; ++index) {
        if ((index == 106U) || (index == 107U) || (index == 112U)) {
            continue;
        }
        checksum = ((checksum & 1U) ? 0x80000000UL : 0U) + (checksum >> 1U) + sectors[index];
    }
    return checksum;
}

static uint32_t exfat_table_checksum(const uint8_t* table, uint64_t length) {
    uint32_t checksum = 0U;
    uint64_t index;

    for (index = 0U; index < length; ++index) {
        checksum = ((checksum & 1U) ? 0x80000000UL : 0U) + (checksum >> 1U) + table[index];
    }
    return checksum;
}

static mkfs_status build_upcase_table(uint8_t** table_bytes, uint64_t* table_length_bytes) {
    uint8_t* bytes;
    uint32_t codepoint = 0U;
    size_t byte_offset = 0U;
    const size_t capacity = 262144U;

    if ((table_bytes == NULL) || (table_length_bytes == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    bytes = (uint8_t*)malloc(capacity);
    if (bytes == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }

    while (codepoint <= 0xFFFFU) {
        uint32_t mapped = codepoint;

        if ((codepoint >= (uint32_t)'a') && (codepoint <= (uint32_t)'z')) {
            mapped = codepoint - ((uint32_t)'a' - (uint32_t)'A');
        }

        if (mapped == codepoint) {
            uint32_t run = 0U;

            while ((codepoint + run) <= 0xFFFFU) {
                uint32_t probe = codepoint + run;
                uint32_t probe_mapped = probe;

                if ((probe >= (uint32_t)'a') && (probe <= (uint32_t)'z')) {
                    probe_mapped = probe - ((uint32_t)'a' - (uint32_t)'A');
                }
                if (probe_mapped != probe) {
                    break;
                }
                if (run == 0xFFFFU) {
                    break;
                }
                ++run;
            }

            if ((byte_offset + 4U) > capacity) {
                free(bytes);
                return MKFS_STATUS_NO_MEMORY;
            }
            mkfs_store_le16(bytes + byte_offset, 0xFFFFU);
            mkfs_store_le16(bytes + byte_offset + 2U, (uint16_t)run);
            byte_offset += 4U;
            codepoint += run;
        } else {
            if ((byte_offset + 2U) > capacity) {
                free(bytes);
                return MKFS_STATUS_NO_MEMORY;
            }
            mkfs_store_le16(bytes + byte_offset, (uint16_t)mapped);
            byte_offset += 2U;
            ++codepoint;
        }
    }

    *table_bytes = bytes;
    *table_length_bytes = (uint64_t)byte_offset;
    return MKFS_STATUS_OK;
}

static mkfs_status choose_exfat_plan(
    const mkfs_options* options,
    const mkfs_layout* layout,
    uint64_t upcase_length_bytes,
    exfat_plan* plan) {
    uint32_t total_sectors;
    uint32_t fat_offset;
    int have_fallback = 0;
    exfat_plan fallback = { 0 };
    uint8_t shift;

    if ((layout->partition_sector_count > 0xFFFFFFFFULL) || !mkfs_is_power_of_two_u32(options->sector_size)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    total_sectors = (uint32_t)layout->partition_sector_count;
    fat_offset = (uint32_t)mkfs_align_up_u64(24U, options->align_sectors);

    for (shift = 0U; shift < 26U; ++shift) {
        exfat_plan candidate;
        uint64_t cluster_bytes;
        uint32_t fat_length = 1U;
        unsigned int guard;

        memset(&candidate, 0, sizeof(candidate));
        candidate.bytes_per_sector_shift = 0U;
        while (((uint32_t)1U << candidate.bytes_per_sector_shift) != options->sector_size) {
            ++candidate.bytes_per_sector_shift;
        }
        candidate.sectors_per_cluster_shift = shift;
        candidate.sectors_per_cluster = 1U << shift;
        cluster_bytes = (uint64_t)candidate.sectors_per_cluster * (uint64_t)options->sector_size;
        if (cluster_bytes > (32ULL * 1024ULL * 1024ULL)) {
            break;
        }

        for (guard = 0U; guard < 64U; ++guard) {
            uint32_t cluster_heap_offset;
            uint32_t cluster_count;
            uint32_t bitmap_clusters;
            uint32_t upcase_clusters;
            uint32_t used_clusters;
            uint32_t required_fat_length;

            if (fat_offset + fat_length >= total_sectors) {
                break;
            }
            cluster_heap_offset = (uint32_t)mkfs_align_up_u64(
                (uint64_t)fat_offset + (uint64_t)fat_length,
                options->align_sectors
            );
            if (cluster_heap_offset >= total_sectors) {
                break;
            }

            cluster_count = (total_sectors - cluster_heap_offset) / candidate.sectors_per_cluster;
            if ((cluster_count < 3U) || (cluster_count > 0xFFFFFFF5UL)) {
                break;
            }

            bitmap_clusters = (uint32_t)mkfs_align_up_u64(
                (uint64_t)((cluster_count + 7U) / 8U),
                cluster_bytes
            ) / (uint32_t)cluster_bytes;
            upcase_clusters = (uint32_t)mkfs_align_up_u64(upcase_length_bytes, cluster_bytes) / (uint32_t)cluster_bytes;
            used_clusters = bitmap_clusters + upcase_clusters + 1U;
            if (cluster_count < used_clusters) {
                break;
            }

            required_fat_length = (uint32_t)mkfs_align_up_u64(
                ((uint64_t)cluster_count + 2ULL) * 4ULL,
                (uint64_t)options->sector_size
            ) / options->sector_size;
            if (required_fat_length != fat_length) {
                fat_length = required_fat_length;
                continue;
            }

            candidate.fat_offset = fat_offset;
            candidate.fat_length = fat_length;
            candidate.cluster_heap_offset = cluster_heap_offset;
            candidate.cluster_count = cluster_count;
            candidate.bitmap_first_cluster = 2U;
            candidate.bitmap_cluster_count = bitmap_clusters;
            candidate.upcase_first_cluster = candidate.bitmap_first_cluster + bitmap_clusters;
            candidate.upcase_cluster_count = upcase_clusters;
            candidate.root_first_cluster = candidate.upcase_first_cluster + upcase_clusters;
            candidate.used_cluster_count = used_clusters;
            candidate.bitmap_length_bytes = (uint64_t)((cluster_count + 7U) / 8U);
            candidate.upcase_length_bytes = upcase_length_bytes;
            candidate.percent_in_use = (cluster_count != 0U)
                ? (uint32_t)(((uint64_t)used_clusters * 100ULL) / (uint64_t)cluster_count)
                : 0U;

            if (candidate.cluster_count <= 0x00FFFFFEUL) {
                *plan = candidate;
                return MKFS_STATUS_OK;
            }
            if (!have_fallback) {
                fallback = candidate;
                have_fallback = 1;
            }
            break;
        }
    }

    if (have_fallback) {
        *plan = fallback;
        return MKFS_STATUS_OK;
    }
    return MKFS_STATUS_LAYOUT_ERROR;
}

static void build_boot_sector(
    const mkfs_options* options,
    const mkfs_layout* layout,
    const exfat_plan* plan,
    uint8_t* sector) {
    memset(sector, 0, options->sector_size);
    sector[0] = 0xEBU;
    sector[1] = 0x76U;
    sector[2] = 0x90U;
    memcpy(sector + 3U, "EXFAT   ", 8U);
    mkfs_store_le64(sector + 64U, layout->partition_first_lba);
    mkfs_store_le64(sector + 72U, layout->partition_sector_count);
    mkfs_store_le32(sector + 80U, plan->fat_offset);
    mkfs_store_le32(sector + 84U, plan->fat_length);
    mkfs_store_le32(sector + 88U, plan->cluster_heap_offset);
    mkfs_store_le32(sector + 92U, plan->cluster_count);
    mkfs_store_le32(sector + 96U, plan->root_first_cluster);
    mkfs_store_le32(sector + 100U, mkfs_make_volume_serial());
    mkfs_store_le16(sector + 104U, 0x0100U);
    mkfs_store_le16(sector + 106U, 0U);
    sector[108] = plan->bytes_per_sector_shift;
    sector[109] = plan->sectors_per_cluster_shift;
    sector[110] = 1U;
    sector[111] = 0x80U;
    sector[112] = (uint8_t)plan->percent_in_use;
    memset(sector + 120U, 0xF4, 390U);
    sector[510] = 0x55U;
    sector[511] = 0xAAU;
}

static void build_extended_boot_sector(const mkfs_options* options, uint8_t* sector) {
    memset(sector, 0, options->sector_size);
    sector[options->sector_size - 4U] = 0x00U;
    sector[options->sector_size - 3U] = 0x00U;
    sector[options->sector_size - 2U] = 0x55U;
    sector[options->sector_size - 1U] = 0xAAU;
}

static void write_checksum_sector(const mkfs_options* options, uint8_t* sector, uint32_t checksum) {
    uint32_t offset;

    memset(sector, 0, options->sector_size);
    for (offset = 0U; (offset + 4U) <= options->sector_size; offset += 4U) {
        mkfs_store_le32(sector + offset, checksum);
    }
}

static void mark_cluster_allocated(uint8_t* bitmap, uint32_t cluster_index) {
    uint32_t zero_based = cluster_index - 2U;

    bitmap[zero_based / 8U] |= (uint8_t)(1U << (zero_based % 8U));
}

static void set_fat_chain_entry(uint8_t* fat, uint32_t cluster, uint32_t value) {
    mkfs_store_le32(fat + ((size_t)cluster * 4U), value);
}

mkfs_status mkfs_format_exfat(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout) {
    exfat_plan plan;
    uint8_t* upcase_table = NULL;
    uint64_t upcase_length = 0U;
    uint8_t* boot_region = NULL;
    uint8_t* fat_prefix = NULL;
    uint8_t* bitmap = NULL;
    uint8_t* root_dir = NULL;
    uint32_t boot_checksum;
    uint64_t cluster_bytes;
    uint64_t bitmap_offset;
    uint64_t upcase_offset;
    uint64_t root_offset;
    uint32_t cluster;
    mkfs_status status;

    if (options->sector_size < 512U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    status = build_upcase_table(&upcase_table, &upcase_length);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = choose_exfat_plan(options, layout, upcase_length, &plan);
    if (status != MKFS_STATUS_OK) {
        free(upcase_table);
        return status;
    }

    cluster_bytes = (uint64_t)plan.sectors_per_cluster * (uint64_t)options->sector_size;
    boot_region = (uint8_t*)calloc((size_t)options->sector_size, 24U);
    bitmap = (uint8_t*)calloc(1U, (size_t)mkfs_align_up_u64(plan.bitmap_length_bytes, cluster_bytes));
    root_dir = (uint8_t*)calloc(1U, (size_t)cluster_bytes);
    fat_prefix = (uint8_t*)calloc(1U, (size_t)mkfs_align_up_u64(((uint64_t)plan.root_first_cluster + 1ULL) * 4ULL, (uint64_t)options->sector_size));
    if ((boot_region == NULL) || (bitmap == NULL) || (root_dir == NULL) || (fat_prefix == NULL)) {
        free(upcase_table);
        free(boot_region);
        free(bitmap);
        free(root_dir);
        free(fat_prefix);
        return MKFS_STATUS_NO_MEMORY;
    }

    build_boot_sector(options, layout, &plan, boot_region + (0U * options->sector_size));
    for (cluster = 1U; cluster <= 8U; ++cluster) {
        build_extended_boot_sector(options, boot_region + ((size_t)cluster * options->sector_size));
    }
    boot_checksum = exfat_boot_checksum(boot_region, (uint16_t)options->sector_size);
    write_checksum_sector(options, boot_region + (11U * options->sector_size), boot_checksum);
    memcpy(boot_region + (12U * options->sector_size), boot_region, 12U * (size_t)options->sector_size);

    set_fat_chain_entry(fat_prefix, 0U, 0xFFFFFFF8UL);
    set_fat_chain_entry(fat_prefix, 1U, 0xFFFFFFFFUL);
    for (cluster = 0U; cluster < plan.bitmap_cluster_count; ++cluster) {
        uint32_t cluster_index = plan.bitmap_first_cluster + cluster;
        uint32_t value = (cluster + 1U < plan.bitmap_cluster_count) ? (cluster_index + 1U) : 0xFFFFFFFFUL;

        set_fat_chain_entry(fat_prefix, cluster_index, value);
    }
    for (cluster = 0U; cluster < plan.upcase_cluster_count; ++cluster) {
        uint32_t cluster_index = plan.upcase_first_cluster + cluster;
        uint32_t value = (cluster + 1U < plan.upcase_cluster_count) ? (cluster_index + 1U) : 0xFFFFFFFFUL;

        set_fat_chain_entry(fat_prefix, cluster_index, value);
    }
    set_fat_chain_entry(fat_prefix, plan.root_first_cluster, 0xFFFFFFFFUL);

    for (cluster = 0U; cluster < plan.used_cluster_count; ++cluster) {
        mark_cluster_allocated(bitmap, 2U + cluster);
    }

    root_dir[0] = 0x81U;
    root_dir[1] = 0x00U;
    mkfs_store_le32(root_dir + 20U, plan.bitmap_first_cluster);
    mkfs_store_le64(root_dir + 24U, plan.bitmap_length_bytes);

    root_dir[32U] = 0x82U;
    mkfs_store_le32(root_dir + 36U, exfat_table_checksum(upcase_table, upcase_length));
    mkfs_store_le32(root_dir + 52U, plan.upcase_first_cluster);
    mkfs_store_le64(root_dir + 56U, upcase_length);

    status = mkfs_media_write_at(media, layout->partition_offset_bytes, boot_region, 24U * (size_t)options->sector_size);
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }

    status = mkfs_media_zero_range(
        media,
        layout->partition_offset_bytes + ((uint64_t)plan.fat_offset * (uint64_t)options->sector_size),
        (uint64_t)plan.fat_length * (uint64_t)options->sector_size
    );
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }

    status = mkfs_media_write_at(
        media,
        layout->partition_offset_bytes + ((uint64_t)plan.fat_offset * (uint64_t)options->sector_size),
        fat_prefix,
        (size_t)mkfs_align_up_u64(((uint64_t)plan.root_first_cluster + 1ULL) * 4ULL, (uint64_t)options->sector_size)
    );
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }

    bitmap_offset = layout->partition_offset_bytes
        + ((uint64_t)plan.cluster_heap_offset * (uint64_t)options->sector_size)
        + ((uint64_t)(plan.bitmap_first_cluster - 2U) * cluster_bytes);
    upcase_offset = layout->partition_offset_bytes
        + ((uint64_t)plan.cluster_heap_offset * (uint64_t)options->sector_size)
        + ((uint64_t)(plan.upcase_first_cluster - 2U) * cluster_bytes);
    root_offset = layout->partition_offset_bytes
        + ((uint64_t)plan.cluster_heap_offset * (uint64_t)options->sector_size)
        + ((uint64_t)(plan.root_first_cluster - 2U) * cluster_bytes);

    status = mkfs_media_zero_range(media, bitmap_offset, (uint64_t)plan.bitmap_cluster_count * cluster_bytes);
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }
    status = mkfs_media_write_at(media, bitmap_offset, bitmap, (size_t)mkfs_align_up_u64(plan.bitmap_length_bytes, cluster_bytes));
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }

    status = mkfs_media_zero_range(media, upcase_offset, (uint64_t)plan.upcase_cluster_count * cluster_bytes);
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }
    status = mkfs_media_write_at(media, upcase_offset, upcase_table, (size_t)upcase_length);
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }

    status = mkfs_media_zero_range(media, root_offset, cluster_bytes);
    if (status != MKFS_STATUS_OK) {
        goto cleanup;
    }
    status = mkfs_media_write_at(media, root_offset, root_dir, (size_t)cluster_bytes);

cleanup:
    free(upcase_table);
    free(boot_region);
    free(bitmap);
    free(root_dir);
    free(fat_prefix);
    return status;
}
