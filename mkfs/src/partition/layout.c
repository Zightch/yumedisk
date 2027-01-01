#include "internal.h"

#include "../common/util.h"

#include <stdlib.h>
#include <string.h>

struct mkfs_partition_plan_handle {
    mkfs_partition_layout layout;
    /* The public const pointer never aliases the geometry used by I/O. */
    mkfs_partition_layout view;
};

static int align_up_checked(uint64_t value, uint64_t alignment, uint64_t* out)
{
    if (alignment == 0U) {
        return 0;
    }
    if (value > (UINT64_MAX - (alignment - 1U))) {
        return 0;
    }
    *out = ((value + alignment - 1U) / alignment) * alignment;
    return 1;
}

static int multiply_u64_checked(uint64_t lhs, uint64_t rhs, uint64_t* out)
{
    if ((lhs != 0U) && (rhs > (UINT64_MAX / lhs))) {
        return 0;
    }
    *out = lhs * rhs;
    return 1;
}

static mkfs_status validate_request(
    uint64_t disk_size_bytes,
    const mkfs_partition_request* request)
{
    if ((request == NULL) || (disk_size_bytes == 0U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((request->kind != MKFS_PARTITION_GPT) &&
        (request->kind != MKFS_PARTITION_MBR)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (!mkfs_is_valid_sector_size(request->sector_size)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (request->align_sectors == 0U) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((disk_size_bytes % (uint64_t)request->sector_size) != 0U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status build_gpt_layout(
    const mkfs_partition_request* request,
    uint64_t disk_size_bytes,
    mkfs_partition_layout* layout)
{
    uint64_t sector_size = (uint64_t)request->sector_size;
    uint64_t total_sectors = disk_size_bytes / sector_size;
    uint32_t gpt_entry_count = 128U;
    uint32_t gpt_entry_size = 128U;
    uint32_t gpt_entry_sectors = (uint32_t)(
        mkfs_align_up_u64(
            (uint64_t)gpt_entry_count * (uint64_t)gpt_entry_size,
            sector_size) /
        sector_size);
    uint64_t primary_entries_lba;
    uint64_t primary_entries_end_lba;
    uint64_t backup_header_lba;
    uint64_t backup_entries_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint64_t partition_first_lba;
    uint64_t partition_last_exclusive_lba;
    uint64_t partition_offset_bytes;
    uint64_t partition_size_bytes;

    if (total_sectors <= (2ULL + (2ULL * (uint64_t)gpt_entry_sectors))) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    primary_entries_lba = 2U;
    primary_entries_end_lba = primary_entries_lba + (uint64_t)gpt_entry_sectors - 1U;
    backup_header_lba = total_sectors - 1U;
    backup_entries_lba = backup_header_lba - (uint64_t)gpt_entry_sectors;
    first_usable_lba = primary_entries_end_lba + 1U;
    last_usable_lba = backup_entries_lba - 1U;

    if (!align_up_checked(
            first_usable_lba,
            (uint64_t)request->align_sectors,
            &partition_first_lba)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    partition_last_exclusive_lba = mkfs_align_down_u64(
        last_usable_lba + 1U,
        (uint64_t)request->align_sectors);
    if (partition_last_exclusive_lba <= partition_first_lba) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (!multiply_u64_checked(
            partition_first_lba, sector_size, &partition_offset_bytes)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (!multiply_u64_checked(
            partition_last_exclusive_lba - partition_first_lba,
            sector_size,
            &partition_size_bytes)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if ((partition_offset_bytes > disk_size_bytes) ||
        (partition_size_bytes > (disk_size_bytes - partition_offset_bytes))) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->kind = MKFS_PARTITION_GPT;
    layout->sector_size = request->sector_size;
    layout->align_sectors = request->align_sectors;
    layout->disk_size_bytes = disk_size_bytes;
    layout->total_sectors = total_sectors;
    layout->first_usable_lba = first_usable_lba;
    layout->last_usable_lba = last_usable_lba;
    layout->partition_first_lba = partition_first_lba;
    layout->partition_last_lba = partition_last_exclusive_lba - 1U;
    layout->partition_sector_count = layout->partition_last_lba - layout->partition_first_lba + 1U;
    layout->partition_offset_bytes = partition_offset_bytes;
    layout->partition_size_bytes = partition_size_bytes;
    layout->gpt_primary_header_lba = 1U;
    layout->gpt_primary_entries_lba = primary_entries_lba;
    layout->gpt_backup_entries_lba = backup_entries_lba;
    layout->gpt_backup_header_lba = backup_header_lba;
    layout->gpt_entry_count = gpt_entry_count;
    layout->gpt_entry_size = gpt_entry_size;
    layout->gpt_entry_sectors = gpt_entry_sectors;
    return MKFS_STATUS_OK;
}

static mkfs_status build_mbr_layout(
    const mkfs_partition_request* request,
    uint64_t disk_size_bytes,
    mkfs_partition_layout* layout)
{
    uint64_t sector_size = (uint64_t)request->sector_size;
    uint64_t total_sectors = disk_size_bytes / sector_size;
    uint64_t partition_first_lba;
    uint64_t partition_last_exclusive_lba;
    uint64_t partition_sector_count;
    uint64_t partition_offset_bytes;
    uint64_t partition_size_bytes;

    if (total_sectors <= 1U) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    if (!align_up_checked(1U, (uint64_t)request->align_sectors, &partition_first_lba)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    partition_last_exclusive_lba = mkfs_align_down_u64(
        total_sectors,
        (uint64_t)request->align_sectors);
    if (partition_last_exclusive_lba <= partition_first_lba) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    partition_sector_count = partition_last_exclusive_lba - partition_first_lba;
    if ((partition_first_lba > 0xFFFFFFFFULL) ||
        (partition_sector_count > UINT32_MAX) ||
        (partition_last_exclusive_lba - 1U > UINT32_MAX)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (!multiply_u64_checked(
            partition_first_lba, sector_size, &partition_offset_bytes)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (!multiply_u64_checked(
            partition_sector_count, sector_size, &partition_size_bytes)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if ((partition_offset_bytes > disk_size_bytes) ||
        (partition_size_bytes > (disk_size_bytes - partition_offset_bytes))) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->kind = MKFS_PARTITION_MBR;
    layout->sector_size = request->sector_size;
    layout->align_sectors = request->align_sectors;
    layout->disk_size_bytes = disk_size_bytes;
    layout->total_sectors = total_sectors;
    layout->first_usable_lba = 1U;
    layout->last_usable_lba = total_sectors - 1U;
    layout->partition_first_lba = partition_first_lba;
    layout->partition_last_lba = partition_last_exclusive_lba - 1U;
    layout->partition_sector_count = partition_sector_count;
    layout->partition_offset_bytes = partition_offset_bytes;
    layout->partition_size_bytes = partition_size_bytes;
    return MKFS_STATUS_OK;
}

static int layouts_equal(
    const mkfs_partition_layout* lhs,
    const mkfs_partition_layout* rhs)
{
    return (lhs->kind == rhs->kind) &&
           (lhs->sector_size == rhs->sector_size) &&
           (lhs->align_sectors == rhs->align_sectors) &&
           (lhs->disk_size_bytes == rhs->disk_size_bytes) &&
           (lhs->total_sectors == rhs->total_sectors) &&
           (lhs->first_usable_lba == rhs->first_usable_lba) &&
           (lhs->last_usable_lba == rhs->last_usable_lba) &&
           (lhs->partition_first_lba == rhs->partition_first_lba) &&
           (lhs->partition_last_lba == rhs->partition_last_lba) &&
           (lhs->partition_sector_count == rhs->partition_sector_count) &&
           (lhs->partition_offset_bytes == rhs->partition_offset_bytes) &&
           (lhs->partition_size_bytes == rhs->partition_size_bytes) &&
           (lhs->gpt_primary_header_lba == rhs->gpt_primary_header_lba) &&
           (lhs->gpt_primary_entries_lba == rhs->gpt_primary_entries_lba) &&
           (lhs->gpt_backup_entries_lba == rhs->gpt_backup_entries_lba) &&
           (lhs->gpt_backup_header_lba == rhs->gpt_backup_header_lba) &&
           (lhs->gpt_entry_count == rhs->gpt_entry_count) &&
           (lhs->gpt_entry_size == rhs->gpt_entry_size) &&
           (lhs->gpt_entry_sectors == rhs->gpt_entry_sectors);
}

mkfs_status mkfs_partition_plan(
    uint64_t disk_size_bytes,
    const mkfs_partition_request* request,
    mkfs_partition_layout* out_layout)
{
    mkfs_status status;

    if (out_layout == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    memset(out_layout, 0, sizeof(*out_layout));
    status = validate_request(disk_size_bytes, request);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    if (request->kind == MKFS_PARTITION_GPT) {
        return build_gpt_layout(request, disk_size_bytes, out_layout);
    }
    return build_mbr_layout(request, disk_size_bytes, out_layout);
}

mkfs_status mkfs_partition_resolve(
    const byteio* disk_io,
    const mkfs_partition_layout* layout,
    const mkfs_partition_plan_handle* plan,
    mkfs_partition_layout* out)
{
    mkfs_partition_request request;
    mkfs_status status;

    if (!byteio_is_valid(disk_io) || ((layout == NULL) == (plan == NULL))) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (plan != NULL) {
        layout = &plan->view;
    }
    if (layout->disk_size_bytes != disk_io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (plan != NULL) {
        *out = plan->layout;
    } else {
        request.kind = layout->kind;
        request.sector_size = layout->sector_size;
        request.align_sectors = layout->align_sectors;
        status = mkfs_partition_plan(disk_io->size_bytes, &request, out);
        if (status != MKFS_STATUS_OK) {
            return status;
        }
    }
    return layouts_equal(layout, out) ? MKFS_STATUS_OK : MKFS_STATUS_LAYOUT_ERROR;
}

mkfs_status mkfs_partition_plan_prepare(
    uint64_t disk_size_bytes,
    const mkfs_partition_request* request,
    mkfs_partition_plan_handle** out_plan)
{
    mkfs_partition_layout layout;
    mkfs_partition_plan_handle* plan;
    mkfs_status status;

    if (out_plan == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    *out_plan = NULL;
    status = mkfs_partition_plan(disk_size_bytes, request, &layout);
    if (status != MKFS_STATUS_OK) {
        return status;
    }
    plan = (mkfs_partition_plan_handle*)calloc(1U, sizeof(*plan));
    if (plan == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }
    plan->layout = layout;
    plan->view = layout;
    *out_plan = plan;
    return MKFS_STATUS_OK;
}

void mkfs_partition_plan_destroy(mkfs_partition_plan_handle* plan)
{
    if (plan == NULL) {
        return;
    }
    memset(plan, 0, sizeof(*plan));
    free(plan);
}

const mkfs_partition_layout* mkfs_partition_plan_handle_layout(
    const mkfs_partition_plan_handle* plan)
{
    return (plan != NULL) ? &plan->view : NULL;
}

const char* mkfs_partition_kind_name(mkfs_partition_kind kind)
{
    switch (kind) {
    case MKFS_PARTITION_GPT:
        return "gpt";
    case MKFS_PARTITION_MBR:
        return "mbr";
    default:
        return "invalid";
    }
}
