#include "ntfs_format_internal.h"

#include "tables.h"
#include "../../util.h"

#include <stdlib.h>
#include <string.h>

static mkfs_status build_mft_records(
    const ntfs_plan* plan,
    uint8_t** records_out,
    size_t* records_size_out) {
    uint8_t* records = NULL;
    uint8_t mft_bitmap[32];
    uint8_t root_index_root[64];
    uint8_t root_index_bitmap[8];
    uint8_t dir_index_root[512];
    uint8_t sdh_index_root[64];
    uint8_t sii_index_root[64];
    uint8_t quota_q_index_root[256];
    uint8_t quota_o_index_root[128];
    uint8_t objid_o_index_root[64];
    uint8_t reparse_r_index_root[64];
    size_t root_index_root_size = 0U;
    size_t dir_index_root_size = 0U;
    size_t sdh_index_root_size = 0U;
    size_t sii_index_root_size = 0U;
    size_t quota_q_index_root_size = 0U;
    size_t quota_o_index_root_size = 0U;
    size_t objid_o_index_root_size = 0U;
    size_t reparse_r_index_root_size = 0U;
    size_t root_sd_size = 0U;
    size_t metadata_sd_size = 0U;
    size_t root_txf_size = 0U;
    size_t upcase_info_size = 0U;
    uint64_t root_reference = ntfs_file_reference_for_record(5U);
    uint64_t extend_reference = ntfs_file_reference_for_record(11U);
    const uint8_t* root_sd = ntfs_root_security_descriptor(&root_sd_size);
    const uint8_t* metadata_sd = ntfs_metadata_security_descriptor(&metadata_sd_size);
    const uint8_t* root_txf_data = ntfs_root_txf_data(&root_txf_size);
    const uint8_t* upcase_info = ntfs_upcase_info(&upcase_info_size);
    uint32_t record_number;
    mkfs_status status;

    if ((plan == NULL) || (records_out == NULL) || (records_size_out == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    records = (uint8_t*)calloc(1U, (size_t)(plan->used_mft_records * plan->record_size));
    if (records == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }

    memset(mft_bitmap, 0, sizeof(mft_bitmap));
    for (record_number = 0U; record_number < plan->used_mft_records; ++record_number) {
        if (ntfs_is_allocated_mft_record(record_number)) {
            ntfs_mark_mft_record_used(mft_bitmap, record_number);
        }
    }

    memset(root_index_bitmap, 0, sizeof(root_index_bitmap));
    root_index_bitmap[0] = 0x01U;

    status = ntfs_build_root_index_root(root_index_root, sizeof(root_index_root), &root_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_extend_index_root(plan, dir_index_root, sizeof(dir_index_root), &dir_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_SECURITY_HASH, sdh_index_root, sizeof(sdh_index_root), &sdh_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_ULONG, sii_index_root, sizeof(sii_index_root), &sii_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_quota_q_index_root(plan, quota_q_index_root, sizeof(quota_q_index_root), &quota_q_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_quota_o_index_root(plan, quota_o_index_root, sizeof(quota_o_index_root), &quota_o_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_ULONGS, objid_o_index_root, sizeof(objid_o_index_root), &objid_o_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }
    status = ntfs_build_empty_index_root(plan, 0U, NTFS_COLLATION_ULONGS, reparse_r_index_root, sizeof(reparse_r_index_root), &reparse_r_index_root_size);
    if (status != MKFS_STATUS_OK) {
        free(records);
        return status;
    }

    for (record_number = 0U; record_number < plan->used_mft_records; ++record_number) {
        ntfs_record_builder builder;
        uint8_t* record = records + ((size_t)record_number * (size_t)plan->record_size);
        const char* metadata_name = ntfs_metadata_name_for_record(record_number);
        uint16_t record_flags = 0U;
        uint16_t link_count = 1U;
        uint16_t sequence_number = ntfs_sequence_number_for_record(record_number);

        if (!ntfs_is_allocated_mft_record(record_number) && !((record_number >= 12U) && (record_number <= 15U))) {
            continue;
        }
        if (ntfs_is_allocated_mft_record(record_number)) {
            record_flags |= NTFS_RECORD_FLAG_IN_USE;
        }
        if ((record_number == 5U) || (record_number == 11U)) {
            record_flags |= NTFS_RECORD_FLAG_DIRECTORY;
        }
        if (ntfs_is_view_index_record(record_number)) {
            record_flags |= NTFS_RECORD_FLAG_INDEX_PRESENT;
        }
        if (ntfs_is_extend_child_record(record_number)) {
            record_flags |= NTFS_RECORD_FLAG_EXTENSION;
        }
        if (((record_number >= 12U) && (record_number <= 15U)) || ntfs_is_reserved_gap_record(record_number)) {
            link_count = 0U;
        }

        ntfs_record_begin(&builder, record, plan->record_size, plan->sector_size, record_number, sequence_number);
        status = ntfs_record_add_standard_information(
            &builder,
            plan->timestamp_filetime,
            ntfs_standard_information_flags_for_record(record_number)
        );
        if (status != MKFS_STATUS_OK) {
            free(records);
            return status;
        }

        switch (record_number) {
        case 0U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, ntfs_extent_allocated_size(plan, &plan->mft_extent), plan->mft_extent.data_size, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->mft_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_BITMAP, NULL, 0U, plan, &plan->mft_bitmap_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_BITMAP, "$BITMAP", 0U, mft_bitmap, (uint32_t)plan->mft_bitmap_size);
            }
            break;
        case 1U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, ntfs_extent_allocated_size(plan, &plan->mftmirr_extent), plan->mftmirr_extent.data_size, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->mftmirr_extent);
            }
            break;
        case 2U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, ntfs_extent_allocated_size(plan, &plan->logfile_extent), plan->logfile_extent.data_size, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->logfile_extent);
            }
            break;
        case 3U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_volume_name(&builder, "");
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_volume_information(&builder, 3U, 1U, 0U);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, NULL, 0U, NULL, 0U);
            }
            break;
        case 4U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, ntfs_extent_allocated_size(plan, &plan->attrdef_extent), plan->attrdef_extent.data_size, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->attrdef_extent);
            }
            break;
        case 5U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_SECURITY_DESCRIPTOR, NULL, 0U, root_sd, (uint32_t)root_sd_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$I30", 0U, root_index_root, (uint32_t)root_index_root_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_INDEX_ALLOCATION, "$I30", 0U, plan, &plan->root_index_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_BITMAP, "$I30", 0U, root_index_bitmap, (uint32_t)sizeof(root_index_bitmap));
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_LOGGED_UTILITY_STREAM, "$TXF_DATA", 0U, root_txf_data, (uint32_t)root_txf_size);
            }
            break;
        case 6U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, ntfs_extent_allocated_size(plan, &plan->volume_bitmap_extent), plan->volume_bitmap_size, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->volume_bitmap_extent);
            }
            break;
        case 7U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, ntfs_extent_allocated_size(plan, &plan->boot_extent), plan->boot_extent.data_size, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->boot_extent);
            }
            break;
        case 8U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, NULL, 0U, NULL, 0U);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, "$Bad", 0U, NULL, 0U);
            }
            break;
        case 9U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, "$SDS", 0U, NULL, 0U);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$SDH", 0U, sdh_index_root, (uint32_t)sdh_index_root_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$SII", 0U, sii_index_root, (uint32_t)sii_index_root_size);
            }
            break;
        case 10U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, ntfs_extent_allocated_size(plan, &plan->upcase_extent), plan->upcase_extent.data_size, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_nonresident_single_run(&builder, NTFS_ATTR_DATA, NULL, 0U, plan, &plan->upcase_extent);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, "$Info", 0U, upcase_info, (uint32_t)upcase_info_size);
            }
            break;
        case 11U:
            status = ntfs_record_add_file_name(&builder, root_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$I30", 0U, dir_index_root, (uint32_t)dir_index_root_size);
            }
            break;
        case 12U:
        case 13U:
        case 14U:
        case 15U:
            status = ntfs_record_add_resident(&builder, NTFS_ATTR_SECURITY_DESCRIPTOR, NULL, 0U, metadata_sd, (uint32_t)metadata_sd_size);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_DATA, NULL, 0U, NULL, 0U);
            }
            break;
        case 17U:
            status = ntfs_record_add_file_name(&builder, extend_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$O", 0U, objid_o_index_root, (uint32_t)objid_o_index_root_size);
            }
            break;
        case 18U:
            status = ntfs_record_add_file_name(&builder, extend_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$R", 0U, reparse_r_index_root, (uint32_t)reparse_r_index_root_size);
            }
            break;
        case 19U:
            status = ntfs_record_add_file_name(&builder, extend_reference, plan->timestamp_filetime, 0U, 0U, ntfs_file_name_flags_for_record(record_number), metadata_name);
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$O", 0U, quota_o_index_root, (uint32_t)quota_o_index_root_size);
            }
            if (status == MKFS_STATUS_OK) {
                status = ntfs_record_add_resident(&builder, NTFS_ATTR_INDEX_ROOT, "$Q", 0U, quota_q_index_root, (uint32_t)quota_q_index_root_size);
            }
            break;
        default:
            break;
        }

        if (status != MKFS_STATUS_OK) {
            free(records);
            return status;
        }
        ntfs_record_end(&builder, record_flags, link_count);
    }

    *records_out = records;
    *records_size_out = (size_t)plan->used_mft_records * (size_t)plan->record_size;
    return MKFS_STATUS_OK;
}

mkfs_status ntfs_write_mft(
    img_file* volume_file,
    const ntfs_plan* plan) {
    uint8_t* records = NULL;
    size_t records_size = 0U;
    mkfs_status status = build_mft_records(plan, &records, &records_size);

    if (status != MKFS_STATUS_OK) {
        return status;
    }

    status = ntfs_write_extent_contents(volume_file, plan, &plan->mft_extent, records, records_size);
    if (status == MKFS_STATUS_OK) {
        status = ntfs_write_extent_contents(volume_file, plan, &plan->mftmirr_extent, records, (size_t)(4U * plan->record_size));
    }

    free(records);
    return status;
}

