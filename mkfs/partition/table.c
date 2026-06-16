#include "partition.h"

#include "../util.h"

#include <stdlib.h>
#include <string.h>

static void lba_to_chs(uint32_t lba, uint8_t* chs) {
    const uint32_t sectors_per_track = 63U;
    const uint32_t heads = 255U;
    uint32_t cylinder;
    uint32_t head;
    uint32_t sector;

    cylinder = lba / (heads * sectors_per_track);
    if (cylinder > 1023U) {
        chs[0] = 0xFEU;
        chs[1] = 0xFFU;
        chs[2] = 0xFFU;
        return;
    }

    head = (lba / sectors_per_track) % heads;
    sector = (lba % sectors_per_track) + 1U;

    chs[0] = (uint8_t)head;
    chs[1] = (uint8_t)(((cylinder >> 2U) & 0xC0U) | (sector & 0x3FU));
    chs[2] = (uint8_t)(cylinder & 0xFFU);
}

static mkfs_status write_mbr_partition_table(
    mkfs_file* backend_file,
    const mkfs_options* options,
    const mkfs_layout* layout,
    const mkfs_partition_type* partition_type) {
    uint8_t sector[4096];
    uint32_t start_lba = (uint32_t)layout->partition_first_lba;
    uint32_t sector_count = (uint32_t)layout->partition_sector_count;

    if ((options->sector_size > sizeof(sector)) || (layout->partition_first_lba > 0xFFFFFFFFULL) || (layout->partition_sector_count > 0xFFFFFFFFULL)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(sector, 0, sizeof(sector));
    sector[446] = 0x00U;
    lba_to_chs(start_lba, sector + 447U);
    sector[450] = partition_type->mbr_partition_type;
    lba_to_chs(start_lba + sector_count - 1U, sector + 451U);
    mkfs_store_le32(sector + 454U, start_lba);
    mkfs_store_le32(sector + 458U, sector_count);
    sector[510] = 0x55U;
    sector[511] = 0xAAU;

    return mkfs_file_write_at(backend_file, 0U, sector, options->sector_size);
}

static mkfs_status write_protective_mbr(
    mkfs_file* backend_file,
    const mkfs_options* options,
    const mkfs_layout* layout) {
    uint8_t sector[4096];
    uint32_t max_count;

    if (options->sector_size > sizeof(sector)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(sector, 0, sizeof(sector));
    sector[446] = 0x00U;
    sector[450] = 0xEEU;
    lba_to_chs(1U, sector + 447U);
    lba_to_chs(0xFFFFFFFFU, sector + 451U);
    mkfs_store_le32(sector + 454U, 1U);
    max_count = (layout->total_sectors > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)(layout->total_sectors - 1U);
    mkfs_store_le32(sector + 458U, max_count);
    sector[510] = 0x55U;
    sector[511] = 0xAAU;
    return mkfs_file_write_at(backend_file, 0U, sector, options->sector_size);
}

static void write_gpt_entry(uint8_t* entry, const mkfs_layout* layout, const mkfs_guid* unique_guid) {
    static const uint8_t basic_data_type_guid[16] = {
        0xA2U, 0xA0U, 0xD0U, 0xEBU,
        0xE5U, 0xB9U,
        0x33U, 0x44U,
        0x87U, 0xC0U,
        0x68U, 0xB6U, 0xB7U, 0x26U, 0x99U, 0xC7U
    };

    memset(entry, 0, 128U);
    memcpy(entry + 0U, basic_data_type_guid, sizeof(basic_data_type_guid));
    memcpy(entry + 16U, unique_guid->bytes, sizeof(unique_guid->bytes));
    mkfs_store_le64(entry + 32U, layout->partition_first_lba);
    mkfs_store_le64(entry + 40U, layout->partition_last_lba);
    mkfs_ascii_to_utf16le(entry + 56U, 36U, "YumeDisk Volume");
}

static void write_gpt_header(
    uint8_t* sector,
    const mkfs_options* options,
    const mkfs_layout* layout,
    uint64_t current_lba,
    uint64_t backup_lba,
    uint64_t partition_entries_lba,
    const mkfs_guid* disk_guid,
    uint32_t entries_crc32) {
    uint32_t header_crc32;

    memset(sector, 0, options->sector_size);
    memcpy(sector + 0U, "EFI PART", 8U);
    mkfs_store_le32(sector + 8U, 0x00010000UL);
    mkfs_store_le32(sector + 12U, 92U);
    mkfs_store_le64(sector + 24U, current_lba);
    mkfs_store_le64(sector + 32U, backup_lba);
    mkfs_store_le64(sector + 40U, layout->first_usable_lba);
    mkfs_store_le64(sector + 48U, layout->last_usable_lba);
    memcpy(sector + 56U, disk_guid->bytes, sizeof(disk_guid->bytes));
    mkfs_store_le64(sector + 72U, partition_entries_lba);
    mkfs_store_le32(sector + 80U, layout->gpt_entry_count);
    mkfs_store_le32(sector + 84U, layout->gpt_entry_size);
    mkfs_store_le32(sector + 88U, entries_crc32);
    mkfs_store_le32(sector + 16U, 0U);
    header_crc32 = mkfs_crc32(sector, 92U);
    mkfs_store_le32(sector + 16U, header_crc32);
}

static mkfs_status write_gpt_partition_table(
    mkfs_file* backend_file,
    const mkfs_options* options,
    const mkfs_layout* layout) {
    uint8_t header[4096];
    mkfs_guid disk_guid;
    mkfs_guid partition_guid;
    uint8_t* entries = NULL;
    size_t entries_size;
    uint32_t entries_crc32;
    mkfs_status status;

    if (options->sector_size > sizeof(header)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    entries_size = (size_t)layout->gpt_entry_count * (size_t)layout->gpt_entry_size;
    entries = (uint8_t*)calloc(entries_size, 1U);
    if (entries == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }

    mkfs_fill_random_bytes(disk_guid.bytes, sizeof(disk_guid.bytes));
    mkfs_fill_random_bytes(partition_guid.bytes, sizeof(partition_guid.bytes));
    write_gpt_entry(entries, layout, &partition_guid);
    entries_crc32 = mkfs_crc32(entries, entries_size);

    status = write_protective_mbr(backend_file, options, layout);
    if (status != MKFS_STATUS_OK) {
        free(entries);
        return status;
    }

    status = mkfs_file_write_at(
        backend_file,
        layout->gpt_primary_entries_lba * (uint64_t)options->sector_size,
        entries,
        entries_size
    );
    if (status != MKFS_STATUS_OK) {
        free(entries);
        return status;
    }

    status = mkfs_file_write_at(
        backend_file,
        layout->gpt_backup_entries_lba * (uint64_t)options->sector_size,
        entries,
        entries_size
    );
    if (status != MKFS_STATUS_OK) {
        free(entries);
        return status;
    }

    write_gpt_header(
        header,
        options,
        layout,
        layout->gpt_primary_header_lba,
        layout->gpt_backup_header_lba,
        layout->gpt_primary_entries_lba,
        &disk_guid,
        entries_crc32
    );
    status = mkfs_file_write_at(
        backend_file,
        layout->gpt_primary_header_lba * (uint64_t)options->sector_size,
        header,
        options->sector_size
    );
    if (status != MKFS_STATUS_OK) {
        free(entries);
        return status;
    }

    write_gpt_header(
        header,
        options,
        layout,
        layout->gpt_backup_header_lba,
        layout->gpt_primary_header_lba,
        layout->gpt_backup_entries_lba,
        &disk_guid,
        entries_crc32
    );
    status = mkfs_file_write_at(
        backend_file,
        layout->gpt_backup_header_lba * (uint64_t)options->sector_size,
        header,
        options->sector_size
    );
    free(entries);
    return status;
}

mkfs_status mkfs_partition_write_table(
    mkfs_file* backend_file,
    const mkfs_options* options,
    const mkfs_layout* layout,
    const mkfs_partition_type* partition_type) {
    if ((backend_file == NULL) || (options == NULL) || (layout == NULL) || (partition_type == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (options->partition_kind == MKFS_PARTITION_MBR) {
        return write_mbr_partition_table(backend_file, options, layout, partition_type);
    }
    if (options->partition_kind == MKFS_PARTITION_GPT) {
        return write_gpt_partition_table(backend_file, options, layout);
    }
    return MKFS_STATUS_INVALID_ARGUMENT;
}
