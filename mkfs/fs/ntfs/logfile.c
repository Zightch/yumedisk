#include "ntfs_format_internal.h"

#include "../../util.h"

#include <string.h>

static uint32_t bit_width_u64(uint64_t value) {
    uint32_t width = 0U;

    while (value != 0U) {
        value >>= 1U;
        ++width;
    }
    return (width == 0U) ? 1U : width;
}

static void build_logfile_restart_page(
    const mkfs_options* options,
    const ntfs_plan* plan,
    uint8_t* page,
    uint32_t page_size,
    uint16_t usn) {
    uint16_t usa_offset = 0x1EU;
    uint16_t usa_count = (uint16_t)(page_size / options->sector_size) + 1U;
    uint16_t restart_area_offset = (uint16_t)mkfs_align_up_u64((uint64_t)usa_offset + ((uint64_t)usa_count * 2ULL), 8U);
    uint16_t restart_area_length = 0x00E0U;
    uint16_t client_array_offset = 0x0040U;
    uint8_t* restart_area = page + restart_area_offset;
    uint8_t* client_record = restart_area + client_array_offset;
    uint32_t sequence_number_bits = 67U - bit_width_u64(plan->logfile_extent.data_size);

    memset(page, 0, page_size);
    memcpy(page + 0U, "RSTR", 4U);
    mkfs_store_le16(page + 4U, usa_offset);
    mkfs_store_le16(page + 6U, usa_count);
    mkfs_store_le64(page + 8U, 0U);
    mkfs_store_le32(page + 16U, page_size);
    mkfs_store_le32(page + 20U, page_size);
    mkfs_store_le16(page + 24U, restart_area_offset);
    mkfs_store_le16(page + 26U, 1U);
    mkfs_store_le16(page + 28U, 1U);

    mkfs_store_le64(restart_area + 0U, 0U);
    mkfs_store_le16(restart_area + 8U, 1U);
    mkfs_store_le16(restart_area + 10U, 0xFFFFU);
    mkfs_store_le16(restart_area + 12U, 0U);
    mkfs_store_le16(restart_area + 14U, 0x0002U);
    mkfs_store_le32(restart_area + 16U, sequence_number_bits);
    mkfs_store_le16(restart_area + 20U, restart_area_length);
    mkfs_store_le16(restart_area + 22U, client_array_offset);
    mkfs_store_le64(restart_area + 24U, plan->logfile_extent.data_size);
    mkfs_store_le32(restart_area + 32U, 0U);
    mkfs_store_le16(restart_area + 36U, 0x0030U);
    mkfs_store_le16(restart_area + 38U, 0x0040U);
    mkfs_store_le32(restart_area + 40U, 1U);

    mkfs_store_le64(client_record + 0U, 0U);
    mkfs_store_le64(client_record + 8U, 0U);
    mkfs_store_le16(client_record + 16U, 0xFFFFU);
    mkfs_store_le16(client_record + 18U, 0xFFFFU);
    mkfs_store_le16(client_record + 20U, 0U);
    mkfs_store_le32(client_record + 28U, 8U);
    mkfs_store_le16(client_record + 32U, (uint16_t)'N');
    mkfs_store_le16(client_record + 34U, (uint16_t)'T');
    mkfs_store_le16(client_record + 36U, (uint16_t)'F');
    mkfs_store_le16(client_record + 38U, (uint16_t)'S');

    ntfs_apply_fixup(page, page_size, options->sector_size, usa_offset, usn);
}

mkfs_status ntfs_write_logfile(
    img_file* volume_file,
    const mkfs_options* options,
    const ntfs_plan* plan) {
    uint32_t page_size = 4096U;
    uint8_t page[4096];
    uint64_t logfile_offset = ntfs_extent_offset_bytes(plan, &plan->logfile_extent);
    mkfs_status status;

    status = ntfs_write_extent_contents(volume_file, plan, &plan->logfile_extent, NULL, 0U);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    if (plan->logfile_extent.data_size < (2ULL * (uint64_t)page_size)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    build_logfile_restart_page(options, plan, page, page_size, 0xB001U);
    status = img_file_write_at(volume_file, logfile_offset, page, page_size);
    if (status != MKFS_STATUS_OK) {
        return status;
    }

    build_logfile_restart_page(options, plan, page, page_size, 0xB002U);
    return img_file_write_at(volume_file, logfile_offset + (uint64_t)page_size, page, page_size);
}
