#include "ntfs.h"

#include "ntfs_format_internal.h"
#include "tables.h"

#include <stdlib.h>
#include <string.h>

mkfs_status ntfs_format_volume(img_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume) {
    ntfs_plan plan;
    uint8_t* attrdef_bytes = NULL;
    uint8_t* mft_bitmap_bytes = NULL;
    uint8_t* upcase_bytes = NULL;
    uint8_t* volume_bitmap = NULL;
    mkfs_status status;
    size_t attrdef_size;
    size_t upcase_size;

    if ((volume_file == NULL) || (options == NULL) || (volume == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    status = ntfs_build_plan(options, volume, &plan);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    attrdef_bytes = (uint8_t*)calloc(1U, NTFS_ATTRDEF_TABLE_BYTES);
    mft_bitmap_bytes = (uint8_t*)calloc(1U, (size_t)plan.mft_bitmap_size);
    upcase_bytes = (uint8_t*)calloc(1U, NTFS_UPCASE_TABLE_BYTES);
    volume_bitmap = (uint8_t*)calloc(1U, (size_t)plan.volume_bitmap_size);
    if ((attrdef_bytes == NULL) || (mft_bitmap_bytes == NULL) || (upcase_bytes == NULL) || (volume_bitmap == NULL)) {
        free(attrdef_bytes);
        free(mft_bitmap_bytes);
        free(upcase_bytes);
        free(volume_bitmap);
        return MKFS_STATUS_NO_MEMORY;
    }

    attrdef_size = ntfs_build_attrdef_table(attrdef_bytes, NTFS_ATTRDEF_TABLE_BYTES);
    upcase_size = ntfs_build_upcase_table(upcase_bytes, NTFS_UPCASE_TABLE_BYTES);
    if ((attrdef_size == 0U) || (upcase_size == 0U)) {
        free(attrdef_bytes);
        free(mft_bitmap_bytes);
        free(upcase_bytes);
        free(volume_bitmap);
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(mft_bitmap_bytes, 0, (size_t)plan.mft_bitmap_size);
    {
        uint32_t record_number;
        for (record_number = 0U; record_number < plan.used_mft_records; ++record_number) {
            if (ntfs_is_allocated_mft_record(record_number)) {
                ntfs_mark_mft_record_used(mft_bitmap_bytes, record_number);
            }
        }
    }

    status = ntfs_build_volume_bitmap(&plan, volume_bitmap);
    if (status != MKFS_STATUS_OK) {
        free(attrdef_bytes);
        free(mft_bitmap_bytes);
        free(upcase_bytes);
        free(volume_bitmap);
        return status;
    }

    status = ntfs_write_boot_regions(volume_file, options, volume, &plan);
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_mft(volume_file, &plan);
    }
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_root_index(volume_file, &plan);
    }
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_extent_contents(volume_file, &plan, &plan.mft_bitmap_extent, mft_bitmap_bytes, (size_t)plan.mft_bitmap_size);
    }
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_extent_contents(volume_file, &plan, &plan.volume_bitmap_extent, volume_bitmap, (size_t)plan.volume_bitmap_size);
    }
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_logfile(volume_file, options, &plan);
    }
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_extent_contents(volume_file, &plan, &plan.attrdef_extent, attrdef_bytes, attrdef_size);
    }
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_extent_contents(volume_file, &plan, &plan.upcase_extent, upcase_bytes, upcase_size);
    }

    free(attrdef_bytes);
    free(mft_bitmap_bytes);
    free(upcase_bytes);
    free(volume_bitmap);
    return status;
}
