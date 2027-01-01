#include "test_util.h"
#include "memory_byteio.h"

#include <mkfs/partition.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

std::uint32_t independent_crc32(const void* data, std::size_t length)
{
    const std::uint8_t* bytes = static_cast<const std::uint8_t*>(data);
    std::uint32_t crc = 0xFFFFFFFFU;

    for (std::size_t index = 0U; index < length; ++index) {
        crc ^= bytes[index];
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) ? (0xEDB88320U ^ (crc >> 1U)) : (crc >> 1U);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

bool all_zero(const std::uint8_t* bytes, std::size_t length)
{
    for (std::size_t i = 0U; i < length; ++i) {
        if (bytes[i] != 0U) {
            return false;
        }
    }
    return true;
}

void test_layout_planning()
{
    mkfs_partition_request request{};
    mkfs_partition_layout layout{};

    request.kind = MKFS_PARTITION_GPT;
    request.sector_size = 512U;
    request.align_sectors = 8U;
    check(mkfs_partition_plan(16ULL * 1024ULL * 1024ULL, &request, &layout) == MKFS_STATUS_OK, "GPT plan succeeds");
    check(layout.kind == MKFS_PARTITION_GPT, "GPT plan records kind");
    check(layout.sector_size == 512U && layout.align_sectors == 8U, "GPT plan records geometry");
    check(layout.total_sectors == 32768U, "GPT total sectors");
    check(layout.gpt_primary_header_lba == 1U, "GPT primary header LBA");
    check(layout.gpt_primary_entries_lba == 2U, "GPT primary entries LBA");
    check(layout.gpt_entry_count == 128U && layout.gpt_entry_size == 128U && layout.gpt_entry_sectors == 32U, "GPT entry geometry");
    check(layout.first_usable_lba == 34U && layout.last_usable_lba == 32734U, "GPT usable range");
    check(layout.gpt_backup_entries_lba == 32735U && layout.gpt_backup_header_lba == 32767U, "GPT backup table area");
    check(layout.partition_first_lba == 40U && layout.partition_last_lba == 32727U, "GPT partition bounds");
    check(layout.partition_sector_count == 32688U, "GPT partition sector count");
    check(layout.partition_offset_bytes == 40ULL * 512ULL, "GPT partition byte offset");
    check(layout.partition_size_bytes == 32688ULL * 512ULL, "GPT partition byte size");

    request.kind = MKFS_PARTITION_MBR;
    check(mkfs_partition_plan(16ULL * 1024ULL * 1024ULL, &request, &layout) == MKFS_STATUS_OK, "MBR plan succeeds");
    check(layout.kind == MKFS_PARTITION_MBR, "MBR plan records kind");
    check(layout.first_usable_lba == 1U && layout.last_usable_lba == 32767U, "MBR usable range");
    check(layout.partition_first_lba == 8U && layout.partition_last_lba == 32767U, "MBR partition bounds");
    check(layout.partition_sector_count == 32760U, "MBR partition sector count");
    check(layout.partition_offset_bytes == 4096U && layout.partition_size_bytes == 32760ULL * 512ULL, "MBR byte bounds");
    check(layout.gpt_entry_count == 0U && layout.gpt_primary_header_lba == 0U, "MBR leaves GPT fields zero");

    request.kind = MKFS_PARTITION_GPT;
    request.sector_size = 4096U;
    request.align_sectors = 8U;
    check(mkfs_partition_plan(64ULL * 1024ULL * 1024ULL, &request, &layout) == MKFS_STATUS_OK, "GPT 4K plan succeeds");
    check(layout.gpt_entry_sectors == 4U, "GPT 4K entry sectors");
    check(layout.first_usable_lba == 6U && layout.last_usable_lba == 16378U, "GPT 4K usable range");
    check(layout.partition_first_lba == 8U && layout.partition_last_lba == 16375U, "GPT 4K aligned partition");
    check(layout.gpt_backup_entries_lba == 16379U && layout.gpt_backup_header_lba == 16383U, "GPT 4K backup area");

    request.kind = MKFS_PARTITION_MBR;
    request.sector_size = 4096U;
    request.align_sectors = 1U;
    check(mkfs_partition_plan(2ULL * 1024ULL * 1024ULL, &request, &layout) == MKFS_STATUS_OK, "MBR 4K plan succeeds");
    check(layout.partition_first_lba == 1U && layout.partition_sector_count == 511U, "MBR 4K partition bounds");
    check(layout.partition_offset_bytes == 4096U && layout.partition_size_bytes == 511ULL * 4096ULL, "MBR 4K byte bounds");
}

void test_plan_rejections()
{
    mkfs_partition_request request{};
    mkfs_partition_layout layout{};

    request.kind = MKFS_PARTITION_GPT;
    request.sector_size = 512U;
    request.align_sectors = 8U;

    check(mkfs_partition_plan(0U, &request, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects zero disk size");
    check(mkfs_partition_plan(1024U, nullptr, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects null request");
    check(mkfs_partition_plan(1024U, &request, nullptr) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects null layout");

    request.sector_size = 0U;
    check(mkfs_partition_plan(1024U, &request, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects zero sector size");
    request.sector_size = 256U;
    check(mkfs_partition_plan(1024U, &request, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects sub-512 sector size");
    request.sector_size = 1024U + 512U;
    check(mkfs_partition_plan(4096U, &request, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects non-power-of-two sector size");
    request.sector_size = 8192U;
    check(mkfs_partition_plan(16384U, &request, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects sector size above 4096");

    request.sector_size = 512U;
    request.align_sectors = 0U;
    check(mkfs_partition_plan(1024U, &request, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects zero alignment");
    request.align_sectors = 8U;
    request.kind = MKFS_PARTITION_INVALID;
    check(mkfs_partition_plan(1024U, &request, &layout) == MKFS_STATUS_INVALID_ARGUMENT, "plan rejects invalid table kind");

    request.kind = MKFS_PARTITION_GPT;
    check(mkfs_partition_plan(1024U + 1U, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR, "plan rejects unaligned disk size");
    check(mkfs_partition_plan(66ULL * 512ULL, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR, "GPT rejects disk with only table area");
    check(mkfs_partition_plan(67ULL * 512ULL, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR, "GPT rejects disk without aligned partition");

    request.kind = MKFS_PARTITION_MBR;
    check(mkfs_partition_plan(512U, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR, "MBR rejects one-sector disk");
    check(mkfs_partition_plan(2ULL * 512ULL, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR, "MBR rejects disk smaller than alignment");
    request.align_sectors = 3U;
    check(mkfs_partition_plan(0x100000002ULL * 512ULL, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR,
          "MBR rejects last LBA beyond 32 bits even if start and count fit");
    request.align_sectors = 0xFFFFFFFFU;
    check(mkfs_partition_plan(1024ULL * 1024ULL, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR, "MBR rejects alignment above disk");
    request.align_sectors = 8U;
    check(
        mkfs_partition_plan(0x100000010ULL * 512ULL, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR,
        "MBR rejects LBA sector count above 32-bit field");

    request.kind = MKFS_PARTITION_GPT;
    request.sector_size = 512U;
    request.align_sectors = 0xFFFFFFFFU;
    check(
        mkfs_partition_plan(1024ULL * 1024ULL, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR,
        "GPT rejects alignment above disk");
    request.align_sectors = 8U;
    check(
        mkfs_partition_plan(UINT64_MAX, &request, &layout) == MKFS_STATUS_LAYOUT_ERROR,
        "plan rejects disk size not divisible by sector size");
    check(
        mkfs_partition_plan((UINT64_MAX / 512ULL) * 512ULL, &request, &layout) == MKFS_STATUS_OK,
        "GPT plan handles maximum aligned capacity without overflow");
    check(
        layout.partition_offset_bytes <= layout.disk_size_bytes &&
            layout.partition_size_bytes <= (layout.disk_size_bytes - layout.partition_offset_bytes),
        "maximum capacity partition remains inside disk");
}

void test_partition_view_bounds_and_io()
{
    const std::uint64_t disk_size = 16ULL * 1024ULL * 1024ULL;
    mkfs_partition_request request{};
    mkfs_partition_layout layout{};
    mkfs_partition_io partition{};

    request.kind = MKFS_PARTITION_MBR;
    request.sector_size = 512U;
    request.align_sectors = 8U;
    check(mkfs_partition_plan(disk_size, &request, &layout) == MKFS_STATUS_OK, "opens view from MBR plan");

    MemoryByteIO disk(disk_size);
    disk.fill_logical(0xCCU);
    check(mkfs_partition_open(disk.descriptor(), &layout, &partition) == MKFS_STATUS_OK, "opens bounded partition view");
    check(byteio_is_valid(&partition.io), "partition view exposes valid ByteIO");
    check(partition.io.size_bytes == layout.partition_size_bytes, "partition ByteIO length is partition size");
    check(disk.count_ops(ByteIoOp::Write) == 0U && disk.count_ops(ByteIoOp::Fill) == 0U && disk.flush_count == 0U,
          "plan and open do not touch disk");

    const std::uint64_t first_absolute = layout.partition_offset_bytes;
    const std::uint64_t last_absolute = first_absolute + layout.partition_size_bytes - 1U;
    std::uint8_t pattern[8] = { 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U };
    std::uint8_t readback[8] = { 0 };

    check(byteio_write_at(&partition.io, 0U, pattern, sizeof(pattern)) == BYTEIO_STATUS_OK, "writes at partition offset zero");
    check(byteio_write_at(&partition.io, partition.io.size_bytes - sizeof(pattern), pattern, sizeof(pattern)) == BYTEIO_STATUS_OK,
          "writes at partition tail");
    check(std::memcmp(disk.logical() + first_absolute, pattern, sizeof(pattern)) == 0, "partition offset zero maps to partition start");
    check(std::memcmp(disk.logical() + last_absolute - sizeof(pattern) + 1U, pattern, sizeof(pattern)) == 0,
          "partition tail maps to whole-disk tail");
    check(byteio_read_at(&partition.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
              std::memcmp(readback, pattern, sizeof(pattern)) == 0,
          "partition read maps back");

    check(byteio_write_at(&partition.io, 3U, pattern, 5U) == BYTEIO_STATUS_OK,
          "unaligned partition write succeeds");
    check(std::memcmp(disk.logical() + first_absolute + 3U, pattern, 5U) == 0,
          "unaligned partition write maps byte offset");
    std::memset(readback, 0, sizeof(readback));
    check(byteio_read_at(&partition.io, 3U, readback, 5U) == BYTEIO_STATUS_OK &&
              std::memcmp(readback, pattern, 5U) == 0,
          "unaligned partition read returns written bytes");
    check(byteio_fill_range(&partition.io, 11U, 3U, 0x77U) == BYTEIO_STATUS_OK &&
              disk.logical()[first_absolute + 11U] == 0x77U &&
              disk.logical()[first_absolute + 13U] == 0x77U,
          "unaligned partition fill maps byte range");

    check(byteio_fill_range(&partition.io, layout.partition_size_bytes - 4U, 4U, 0x5AU) == BYTEIO_STATUS_OK,
          "partition fill delegates non-zero value");
    check(disk.range_has_value(last_absolute - 3U, 4U, 0x5AU), "non-zero fill reaches backing disk");

    check(byteio_write_at(&partition.io, partition.io.size_bytes, nullptr, 0U) == BYTEIO_STATUS_OK,
          "zero-length write at partition end succeeds");
    check(byteio_fill_range(&partition.io, partition.io.size_bytes, 0U, 0x33U) == BYTEIO_STATUS_OK,
          "zero-length fill at partition end succeeds");
    check(byteio_write_at(&partition.io, partition.io.size_bytes + 1U, nullptr, 0U) == BYTEIO_STATUS_OUT_OF_RANGE,
          "zero-length past partition end is out of range");
    check(byteio_read_at(&partition.io, partition.io.size_bytes - 1U, readback, 2U) == BYTEIO_STATUS_OUT_OF_RANGE,
          "read crossing partition end is out of range");
    check(byteio_fill_range(&partition.io, 0U, UINT64_MAX, 0U) == BYTEIO_STATUS_OUT_OF_RANGE,
          "wrapping fill length is out of range");
    check(byteio_write_at(&partition.io, 0U, nullptr, 1U) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "nonzero write with null data is invalid");
    check(byteio_read_at(&partition.io, 0U, nullptr, 1U) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "nonzero read with null buffer is invalid");

    check(partition.io.write_at(&partition.io, partition.io.size_bytes - 2U, pattern, 4U) == BYTEIO_STATUS_OUT_OF_RANGE,
          "direct bridge write validates partition range");
    check(partition.io.read_at(&partition.io, 1U, nullptr, 0U) == BYTEIO_STATUS_OK,
          "direct bridge zero-length read succeeds before null check");
    check(partition.io.fill_range(&partition.io, 0U, 1U, 0U) == BYTEIO_STATUS_OK,
          "direct bridge fill forwards");
    check(partition.io.read_at(&partition.io, 0U, readback, 1U) == BYTEIO_STATUS_OK && readback[0] == 0U,
          "direct bridge fill wrote value");
    check(partition.io.write_at(&partition.io, 0U, nullptr, 1U) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "direct bridge rejects null write data");
    check(partition.io.read_at(&partition.io, 0U, nullptr, 1U) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "direct bridge rejects null read data");
    check(partition.io.write_at(&partition.io, 0U, pattern, UINT64_MAX) == BYTEIO_STATUS_OUT_OF_RANGE,
          "direct bridge rejects wrapping length");

    const std::uint64_t old_flush_count = disk.flush_count;
    check(byteio_flush(&partition.io) == BYTEIO_STATUS_OK, "partition flush succeeds");
    check(disk.flush_count == old_flush_count + 1U, "partition flush delegates to backing disk");
    disk.flush_hook = []() { return BYTEIO_STATUS_IO_ERROR; };
    check(byteio_flush(&partition.io) == BYTEIO_STATUS_IO_ERROR, "partition flush failure propagates");
    disk.flush_hook = []() { return BYTEIO_STATUS_UNSUPPORTED; };
    check(byteio_flush(&partition.io) == BYTEIO_STATUS_UNSUPPORTED, "partition flush unsupported propagates");
    disk.flush_hook = nullptr;

    disk.read_only = true;
    check(byteio_write_at(&partition.io, 0U, pattern, sizeof(pattern)) == BYTEIO_STATUS_READ_ONLY,
          "partition write inherits backing read-only");
    check(byteio_fill_range(&partition.io, 0U, 4U, 0x11U) == BYTEIO_STATUS_READ_ONLY,
          "partition fill inherits backing read-only");
    check(byteio_write_at(&partition.io, 0U, nullptr, 0U) == BYTEIO_STATUS_OK,
          "zero-length write on read-only partition succeeds");
    disk.read_only = false;
    disk.fail_write = true;
    check(byteio_write_at(&partition.io, 0U, pattern, sizeof(pattern)) == BYTEIO_STATUS_IO_ERROR,
          "partition write propagates backing write error");
    disk.fail_write = false;
    disk.fail_fill = true;
    check(byteio_fill_range(&partition.io, 0U, 4U, 0x11U) == BYTEIO_STATUS_IO_ERROR,
          "partition fill propagates backing fill error");
    disk.fail_fill = false;

    check(!disk.has_successful_write_outside(first_absolute, last_absolute + 1U),
          "partition operations never escape its range");
    check(disk.range_has_value(0U, layout.partition_offset_bytes, 0xCCU),
          "sentinel before partition is unchanged");
    check(disk.range_has_value(last_absolute + 1U, disk_size - (last_absolute + 1U), 0xCCU),
          "sentinel after partition is unchanged");
    check(disk.guards_intact(), "provider guards stay intact");

    mkfs_partition_close(&partition);
    check(!byteio_is_valid(&partition.io), "partition close invalidates descriptor");
    check(partition.io.context == nullptr && partition.io.read_at == nullptr, "partition close clears context and callbacks");
    mkfs_partition_close(&partition);
    check(disk.guards_intact(), "double close is harmless");

    mkfs_partition_layout tampered = layout;
    tampered.partition_size_bytes += 512U;
    check(mkfs_partition_open(disk.descriptor(), &tampered, &partition) == MKFS_STATUS_LAYOUT_ERROR,
          "open rejects tampered layout range");
    tampered = layout;
    tampered.sector_size = 4096U;
    check(mkfs_partition_open(disk.descriptor(), &tampered, &partition) == MKFS_STATUS_LAYOUT_ERROR,
          "open rejects tampered sector geometry");
    check(mkfs_partition_open(disk.descriptor(), nullptr, &partition) == MKFS_STATUS_INVALID_ARGUMENT,
          "open rejects null layout");
    check(mkfs_partition_open(disk.descriptor(), &layout, nullptr) == MKFS_STATUS_INVALID_ARGUMENT,
          "open rejects null output");
}

void test_plan_handle_and_capacity_checks()
{
    const std::uint64_t disk_size = 16ULL * 1024ULL * 1024ULL;
    mkfs_partition_request request{};
    mkfs_partition_layout planned{};
    mkfs_partition_plan_handle* handle = NULL;

    request.kind = MKFS_PARTITION_GPT;
    request.sector_size = 512U;
    request.align_sectors = 8U;
    check(mkfs_partition_plan(disk_size, &request, &planned) == MKFS_STATUS_OK,
          "plans reference layout for handle check");
    check(mkfs_partition_plan_prepare(disk_size, &request, &handle) == MKFS_STATUS_OK && handle != NULL,
          "prepares immutable plan handle once");
    const mkfs_partition_layout* handle_layout = mkfs_partition_plan_handle_layout(handle);
    check(handle_layout != NULL, "plan handle exposes layout");
    check(handle_layout != nullptr && std::memcmp(handle_layout, &planned, sizeof(planned)) == 0,
          "plan handle layout matches single plan");
    check(mkfs_partition_plan_handle_layout(NULL) == NULL, "null plan handle has no layout");

    MemoryByteIO disk(disk_size);
    disk.fill_logical(0xCCU);
    mkfs_partition_io partition{};
    check(mkfs_partition_open_planned(disk.descriptor(), handle, &partition) == MKFS_STATUS_OK,
          "opens partition from immutable plan");
    check(partition.io.size_bytes == planned.partition_size_bytes,
          "planned partition ByteIO has planned length");
    mkfs_partition_close(&partition);
    check(mkfs_partition_write_table_planned(disk.descriptor(), handle, 0x07U) == MKFS_STATUS_OK,
          "writes table from immutable plan");
    check(disk.byte_at(510U) == 0x55U && disk.byte_at(511U) == 0xAAU,
          "planned table write creates GPT protective MBR");
    check(!disk.has_successful_write_outside(0U, disk_size),
          "planned table write stays inside disk");
    const auto writes = disk.count_ops(ByteIoOp::Write);
    // Simulate a C caller ignoring const. Alignment alone does not change
    // the byte range, but it must still match the prepared request.
    const_cast<mkfs_partition_layout*>(handle_layout)->align_sectors = 1U;
    check(mkfs_partition_open_planned(disk.descriptor(), handle, &partition) == MKFS_STATUS_LAYOUT_ERROR &&
          !byteio_is_valid(&partition.io), "planned open rejects a modified layout view");
    mkfs_partition_close(&partition);
    check(mkfs_partition_write_table_planned(disk.descriptor(), handle, 0x07U) == MKFS_STATUS_LAYOUT_ERROR &&
          disk.count_ops(ByteIoOp::Write) == writes, "modified plan cannot write a table");
    mkfs_partition_plan_destroy(handle);
    mkfs_partition_plan_destroy(NULL);

    mkfs_partition_plan_handle* large_plan = NULL;
    const std::uint64_t large_size = 64ULL * 1024ULL * 1024ULL;
    check(mkfs_partition_plan_prepare(large_size, &request, &large_plan) == MKFS_STATUS_OK,
          "prepares plan for larger disk");

    MemoryByteIO small_disk(disk_size);
    small_disk.fill_logical(0xCCU);
    check(mkfs_partition_open_planned(small_disk.descriptor(), large_plan, &partition) == MKFS_STATUS_LAYOUT_ERROR,
          "planned open rejects actual capacity different from plan");
    check(small_disk.count_ops(ByteIoOp::Read) == 0U &&
              small_disk.count_ops(ByteIoOp::Write) == 0U &&
              small_disk.count_ops(ByteIoOp::Fill) == 0U &&
              small_disk.flush_count == 0U,
          "planned open capacity mismatch performs no disk I/O");
    check(mkfs_partition_write_table_planned(small_disk.descriptor(), large_plan, 0x07U) == MKFS_STATUS_LAYOUT_ERROR,
          "planned table write rejects actual capacity different from plan");
    check(small_disk.range_has_value(0U, disk_size, 0xCCU) &&
              small_disk.count_ops(ByteIoOp::Write) == 0U &&
              small_disk.count_ops(ByteIoOp::Fill) == 0U &&
              small_disk.flush_count == 0U,
          "planned table capacity mismatch leaves disk untouched");
    check(mkfs_partition_open_planned(small_disk.descriptor(), NULL, &partition) == MKFS_STATUS_INVALID_ARGUMENT,
          "planned open rejects null plan");
    check(mkfs_partition_write_table_planned(small_disk.descriptor(), NULL, 0x07U) == MKFS_STATUS_INVALID_ARGUMENT,
          "planned table write rejects null plan");
    mkfs_partition_plan_destroy(large_plan);
}

void test_gpt_table_write()
{
    const std::uint64_t disk_size = 16ULL * 1024ULL * 1024ULL;
    mkfs_partition_request request{};
    mkfs_partition_layout layout{};

    request.kind = MKFS_PARTITION_GPT;
    request.sector_size = 512U;
    request.align_sectors = 8U;
    check(mkfs_partition_plan(disk_size, &request, &layout) == MKFS_STATUS_OK, "plans GPT for table write");

    MemoryByteIO disk(disk_size);
    disk.fill_logical(0xCCU);
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x07U) == MKFS_STATUS_OK, "writes GPT table");

    const std::uint8_t* mbr = disk.logical();
    check(mbr[510] == 0x55U && mbr[511] == 0xAAU, "protective MBR signature");
    check(mbr[446] == 0x00U && mbr[450] == 0xEEU, "protective MBR partition type");
    check(load_le32(mbr + 454U) == 1U, "protective MBR start LBA");
    check(load_le32(mbr + 458U) == static_cast<std::uint32_t>(layout.total_sectors - 1U), "protective MBR sector count");

    const std::uint8_t* primary = disk.logical() + layout.sector_size;
    const std::uint8_t* backup = disk.logical() + layout.gpt_backup_header_lba * layout.sector_size;
    check(std::memcmp(primary, "EFI PART", 8U) == 0, "primary GPT signature");
    check(std::memcmp(backup, "EFI PART", 8U) == 0, "backup GPT signature");
    check(load_le32(primary + 8U) == 0x00010000U && load_le32(primary + 12U) == 92U, "GPT revision and header size");
    check(load_le64(primary + 24U) == 1U && load_le64(primary + 32U) == layout.gpt_backup_header_lba,
          "primary GPT current and backup LBA");
    check(load_le64(backup + 24U) == layout.gpt_backup_header_lba && load_le64(backup + 32U) == 1U,
          "backup GPT current and alternate LBA");
    check(load_le64(primary + 40U) == layout.first_usable_lba && load_le64(primary + 48U) == layout.last_usable_lba,
          "primary GPT usable LBA range");
    check(load_le64(backup + 40U) == layout.first_usable_lba && load_le64(backup + 48U) == layout.last_usable_lba,
          "backup GPT usable LBA range");
    check(std::memcmp(primary + 56U, backup + 56U, 16U) == 0, "primary and backup GPT share disk GUID");
    check(!all_zero(primary + 56U, 16U), "disk GUID is populated");
    check(load_le32(primary + 80U) == 128U && load_le32(primary + 84U) == 128U, "GPT entry count and size");
    check(load_le64(primary + 72U) == layout.gpt_primary_entries_lba, "primary GPT entries LBA");
    check(load_le64(backup + 72U) == layout.gpt_backup_entries_lba, "backup GPT entries LBA");

    const std::size_t entries_size = 128U * 128U;
    const std::uint8_t* primary_entries = disk.logical() + layout.gpt_primary_entries_lba * layout.sector_size;
    const std::uint8_t* backup_entries = disk.logical() + layout.gpt_backup_entries_lba * layout.sector_size;
    check(std::memcmp(primary_entries, backup_entries, entries_size) == 0, "primary and backup GPT entries match");
    check(load_le32(primary + 88U) == independent_crc32(primary_entries, entries_size), "primary GPT entries CRC");
    check(load_le32(backup + 88U) == independent_crc32(backup_entries, entries_size), "backup GPT entries CRC");

    std::uint8_t header_copy[92];
    std::memcpy(header_copy, primary, sizeof(header_copy));
    std::memset(header_copy + 16U, 0, 4U);
    check(load_le32(primary + 16U) == independent_crc32(header_copy, sizeof(header_copy)), "primary GPT header CRC");
    std::memcpy(header_copy, backup, sizeof(header_copy));
    std::memset(header_copy + 16U, 0, 4U);
    check(load_le32(backup + 16U) == independent_crc32(header_copy, sizeof(header_copy)), "backup GPT header CRC");

    static const std::uint8_t basic_data_guid[16] = {
        0xA2U, 0xA0U, 0xD0U, 0xEBU, 0xE5U, 0xB9U, 0x33U, 0x44U,
        0x87U, 0xC0U, 0x68U, 0xB6U, 0xB7U, 0x26U, 0x99U, 0xC7U
    };
    check(std::memcmp(primary_entries, basic_data_guid, 16U) == 0, "GPT entry type GUID");
    check(!all_zero(primary_entries + 16U, 16U), "GPT partition unique GUID populated");
    check(load_le64(primary_entries + 32U) == layout.partition_first_lba &&
              load_le64(primary_entries + 40U) == layout.partition_last_lba,
          "GPT entry LBA bounds");
    check(all_zero(primary_entries + 128U, entries_size - 128U), "unused GPT entries stay zero");
    const std::uint64_t gap_start_lba = layout.partition_last_lba + 1U;
    const std::uint64_t gap_sector_count = layout.gpt_backup_entries_lba - gap_start_lba;
    check(gap_sector_count > 0U &&
              disk.range_has_value(gap_start_lba * layout.sector_size,
                                   gap_sector_count * layout.sector_size,
                                   0xCCU),
          "gap before backup entries stays untouched");
    check(disk.guards_intact(), "GPT table write keeps provider guards intact");

    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x00U) == MKFS_STATUS_OK,
          "GPT table ignores MBR partition type");
    disk.fail_write = true;
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x07U) == MKFS_STATUS_IO_ERROR,
          "GPT table write maps backing IO error");
    disk.fail_write = false;
    disk.read_only = true;
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x07U) == MKFS_STATUS_UNSUPPORTED,
          "GPT table write maps read-only backing to unsupported");
    disk.read_only = false;

    mkfs_partition_layout tampered = layout;
    tampered.gpt_backup_header_lba -= 1U;
    check(mkfs_partition_write_table(disk.descriptor(), &tampered, 0x07U) == MKFS_STATUS_LAYOUT_ERROR,
          "table write rejects tampered layout");
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x07U) == MKFS_STATUS_OK,
          "table write succeeds after failure reset");
}

void test_mbr_table_write()
{
    const std::uint64_t disk_size = 16ULL * 1024ULL * 1024ULL;
    mkfs_partition_request request{};
    mkfs_partition_layout layout{};

    request.kind = MKFS_PARTITION_MBR;
    request.sector_size = 512U;
    request.align_sectors = 8U;
    check(mkfs_partition_plan(disk_size, &request, &layout) == MKFS_STATUS_OK, "plans MBR for table write");

    MemoryByteIO disk(disk_size);
    disk.fill_logical(0xCCU);
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x0EU) == MKFS_STATUS_OK, "writes MBR table");
    const std::uint8_t* sector = disk.logical();
    check(sector[510] == 0x55U && sector[511] == 0xAAU, "MBR signature");
    check(sector[446] == 0x00U && sector[450] == 0x0EU, "MBR partition type matches formatter");
    check(load_le32(sector + 454U) == static_cast<std::uint32_t>(layout.partition_first_lba), "MBR start LBA");
    check(load_le32(sector + 458U) == static_cast<std::uint32_t>(layout.partition_sector_count), "MBR sector count");
    check(sector[447] != 0U || sector[448] != 0U || sector[449] != 0U, "MBR start CHS populated");
    check(sector[451] != 0U || sector[452] != 0U || sector[453] != 0U, "MBR end CHS populated");
    check(disk.range_has_value(512U, 512U, 0xCCU), "MBR write stays inside sector zero");
    check(disk.guards_intact(), "MBR table write keeps provider guards intact");

    disk.fail_write = true;
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x0CU) == MKFS_STATUS_IO_ERROR, "MBR write maps IO error");
    disk.fail_write = false;
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x00U) == MKFS_STATUS_INVALID_ARGUMENT,
          "MBR rejects zero partition type");
    check(mkfs_partition_write_table(disk.descriptor(), &layout, 0x0CU) == MKFS_STATUS_OK,
          "MBR preserves requested type");

    request.sector_size = 4096U;
    request.align_sectors = 1U;
    check(mkfs_partition_plan(2ULL * 1024ULL * 1024ULL, &request, &layout) == MKFS_STATUS_OK, "plans 4K MBR table");
    MemoryByteIO disk4k(2ULL * 1024ULL * 1024ULL);
    disk4k.fill_logical(0xCCU);
    check(mkfs_partition_write_table(disk4k.descriptor(), &layout, 0x0EU) == MKFS_STATUS_OK, "writes 4K MBR table");
    check(disk4k.byte_at(510U) == 0x55U && disk4k.byte_at(511U) == 0xAAU, "4K MBR signature at byte 510");
    check(disk4k.range_has_value(512U, 4096U - 512U, 0U), "4K MBR write zeroes full logical sector");
    check(disk4k.range_has_value(4096U, 4096U, 0xCCU), "4K MBR does not touch next sector");
}

} // namespace

int main()
{
    test_layout_planning();
    test_plan_rejections();
    test_partition_view_bounds_and_io();
    test_plan_handle_and_capacity_checks();
    test_gpt_table_write();
    test_mbr_table_write();
    return test_report();
}
