#include "ntfs.h"

#include "util.h"

#include <string.h>
#include <time.h>

static uint64_t ntfs_default_logfile_size(uint64_t volume_size_bytes, uint32_t cluster_size) {
    uint64_t size;

    if (volume_size_bytes < (2ULL * 1024ULL * 1024ULL)) {
        size = 256ULL * 1024ULL;
    } else if (volume_size_bytes < 4000000ULL) {
        size = 512ULL * 1024ULL;
    } else if (volume_size_bytes <= (200ULL * 1024ULL * 1024ULL)) {
        size = 2ULL * 1024ULL * 1024ULL;
    } else if (volume_size_bytes >= (12ULL << 30U)) {
        size = 64ULL * 1024ULL * 1024ULL;
    } else {
        size = volume_size_bytes / 200ULL;
    }

    return mkfs_align_up_u64(size, (uint64_t)cluster_size);
}

static uint32_t required_clusters(uint64_t data_size, uint32_t cluster_size) {
    if (data_size == 0U) {
        return 0U;
    }
    return (uint32_t)(mkfs_align_up_u64(data_size, (uint64_t)cluster_size) / (uint64_t)cluster_size);
}

static int8_t encode_size_code(uint32_t size_bytes, uint32_t cluster_size) {
    uint32_t power = 0U;
    uint32_t probe = 1U;

    if ((size_bytes >= cluster_size) && ((size_bytes % cluster_size) == 0U)) {
        return (int8_t)(size_bytes / cluster_size);
    }

    while ((probe < size_bytes) && (power < 31U)) {
        probe <<= 1U;
        ++power;
    }
    if (probe != size_bytes) {
        return 0;
    }
    return (int8_t)(-((int)power));
}

static uint64_t make_filetime_now(void) {
    time_t now = time(NULL);

    if (now < 0) {
        now = 0;
    }
    return ((uint64_t)now + 11644473600ULL) * 10000000ULL;
}

uint64_t ntfs_make_file_reference(uint32_t record_number, uint16_t sequence_number) {
    return ((uint64_t)sequence_number << 48U) | (uint64_t)record_number;
}

mkfs_status ntfs_build_plan(const mkfs_options* options, const mkfs_layout* layout, ntfs_plan* plan) {
    uint64_t current_lcn;
    uint64_t mirror_lcn;

    if ((options == NULL) || (layout == NULL) || (plan == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((options->sector_size != 512U) && (options->sector_size != 4096U)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (!mkfs_is_power_of_two_u32(options->sector_size)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (layout->total_bytes < NTFS_MIN_VOLUME_SIZE_BYTES) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if ((4096U % options->sector_size) != 0U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(plan, 0, sizeof(*plan));
    plan->sector_size = options->sector_size;
    plan->sectors_per_cluster = (options->sector_size < 4096U) ? (4096U / options->sector_size) : 1U;
    plan->cluster_size = plan->sectors_per_cluster * plan->sector_size;
    if ((layout->partition_sector_count % (uint64_t)plan->sectors_per_cluster) != 0U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    plan->record_size = (options->sector_size > 1024U) ? options->sector_size : 1024U;
    plan->index_size = plan->cluster_size;
    plan->record_size_code = encode_size_code(plan->record_size, plan->cluster_size);
    plan->index_size_code = encode_size_code(plan->index_size, plan->cluster_size);
    if ((plan->record_size_code == 0) || (plan->index_size_code == 0)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    plan->mft_record_count = (plan->record_size == 1024U) ? 64U : 16U;
    plan->used_mft_records = NTFS_SYSTEM_RECORD_COUNT;
    if (plan->mft_record_count < plan->used_mft_records) {
        plan->mft_record_count = plan->used_mft_records;
    }
    plan->total_sectors = layout->partition_sector_count;
    plan->total_clusters = layout->partition_sector_count / (uint64_t)plan->sectors_per_cluster;
    if (plan->total_clusters < 1024ULL) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    plan->boot_extent.lcn = 0U;
    plan->boot_extent.data_size = (uint64_t)NTFS_BOOT_SECTOR_COUNT * (uint64_t)plan->sector_size;
    plan->boot_extent.cluster_count = required_clusters(plan->boot_extent.data_size, plan->cluster_size);

    plan->mft_bitmap_size = mkfs_align_up_u64((uint64_t)((plan->mft_record_count + 7U) / 8U), 8U);
    plan->mft_bitmap_extent.lcn = plan->boot_extent.cluster_count;
    plan->mft_bitmap_extent.data_size = plan->mft_bitmap_size;
    plan->mft_bitmap_extent.cluster_count = required_clusters(plan->mft_bitmap_extent.data_size, plan->cluster_size);

    plan->mft_extent.lcn = mkfs_align_up_u64(
        ((plan->mft_bitmap_extent.lcn + (uint64_t)plan->mft_bitmap_extent.cluster_count) > 4U)
            ? (plan->mft_bitmap_extent.lcn + (uint64_t)plan->mft_bitmap_extent.cluster_count)
            : 4U,
        4U
    );
    plan->mft_extent.data_size = (uint64_t)plan->mft_record_count * (uint64_t)plan->record_size;
    plan->mft_extent.cluster_count = required_clusters(plan->mft_extent.data_size, plan->cluster_size);

    current_lcn = plan->mft_extent.lcn + (uint64_t)plan->mft_extent.cluster_count;

    plan->logfile_extent.lcn = current_lcn;
    plan->logfile_extent.data_size = ntfs_default_logfile_size(layout->total_bytes, plan->cluster_size);
    plan->logfile_extent.cluster_count = required_clusters(plan->logfile_extent.data_size, plan->cluster_size);
    current_lcn += (uint64_t)plan->logfile_extent.cluster_count;

    plan->attrdef_extent.lcn = current_lcn;
    plan->attrdef_extent.data_size = NTFS_ATTRDEF_TABLE_BYTES;
    plan->attrdef_extent.cluster_count = required_clusters(plan->attrdef_extent.data_size, plan->cluster_size);
    current_lcn += (uint64_t)plan->attrdef_extent.cluster_count;

    plan->volume_bitmap_size = mkfs_align_up_u64((plan->total_clusters + 7ULL) / 8ULL, 8U);
    plan->volume_bitmap_extent.lcn = current_lcn;
    plan->volume_bitmap_extent.data_size = plan->volume_bitmap_size;
    plan->volume_bitmap_extent.cluster_count = required_clusters(plan->volume_bitmap_extent.data_size, plan->cluster_size);
    current_lcn += (uint64_t)plan->volume_bitmap_extent.cluster_count;

    plan->upcase_extent.lcn = current_lcn;
    plan->upcase_extent.data_size = NTFS_UPCASE_TABLE_BYTES;
    plan->upcase_extent.cluster_count = required_clusters(plan->upcase_extent.data_size, plan->cluster_size);
    current_lcn += (uint64_t)plan->upcase_extent.cluster_count;

    plan->root_index_extent.lcn = current_lcn;
    plan->root_index_extent.data_size = (uint64_t)plan->index_size;
    plan->root_index_extent.cluster_count = required_clusters(plan->root_index_extent.data_size, plan->cluster_size);
    current_lcn += (uint64_t)plan->root_index_extent.cluster_count;

    plan->backup_boot_lcn = plan->total_clusters - 1ULL;
    plan->mftmirr_extent.data_size = 4ULL * (uint64_t)plan->record_size;
    plan->mftmirr_extent.cluster_count = required_clusters(plan->mftmirr_extent.data_size, plan->cluster_size);
    mirror_lcn = mkfs_align_up_u64(plan->total_clusters / 2ULL, 4U);
    if (mirror_lcn < current_lcn) {
        mirror_lcn = current_lcn;
    }
    if ((mirror_lcn + (uint64_t)plan->mftmirr_extent.cluster_count) >= plan->backup_boot_lcn) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    plan->mftmirr_extent.lcn = mirror_lcn;
    plan->volume_serial = ((uint64_t)mkfs_make_volume_serial() << 32U) | (uint64_t)mkfs_make_volume_serial();
    plan->timestamp_filetime = make_filetime_now();
    return MKFS_STATUS_OK;
}
