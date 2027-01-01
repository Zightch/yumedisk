#include "test_util.h"
#include "memory_byteio.h"

#include <mkfs/format.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;

mkfs_format_request format_request(
    mkfs_filesystem_kind filesystem,
    mkfs_partition_kind partition_kind,
    std::uint32_t sector_size = 512U,
    std::uint32_t align_sectors = 8U)
{
    mkfs_format_request request{};
    request.filesystem = filesystem;
    request.partition_kind = partition_kind;
    request.sector_size = sector_size;
    request.align_sectors = align_sectors;
    return request;
}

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

bool is_inside(std::uint64_t offset, std::uint64_t length, std::uint64_t begin, std::uint64_t end)
{
    return (offset >= begin) && (offset <= end) && (length <= (end - offset));
}

void check_expected_mbr_type(
    mkfs_filesystem_kind fs,
    std::uint8_t actual)
{
    std::uint8_t expected = 0U;
    switch (fs) {
    case MKFS_FILESYSTEM_FAT16:
        expected = 0x0EU;
        break;
    case MKFS_FILESYSTEM_FAT32:
        expected = 0x0CU;
        break;
    case MKFS_FILESYSTEM_EXFAT:
    case MKFS_FILESYSTEM_NTFS:
        expected = 0x07U;
        break;
    default:
        break;
    }
    check(actual == expected, "format outcome reports formatter MBR type");
}

void check_table_type_written(
    MemoryByteIO& disk,
    const mkfs_format_request& request,
    const mkfs_format_outcome& outcome)
{
    if (request.partition_kind == MKFS_PARTITION_MBR) {
        check(disk.byte_at(510U) == 0x55U && disk.byte_at(511U) == 0xAAU, "format writes MBR signature");
        check(disk.byte_at(450U) == outcome.filesystem.mbr_partition_type,
              "format writes formatter MBR type into table");
        check(load_le32(disk.logical() + 454U) == outcome.layout.partition_first_lba,
              "format writes MBR start LBA from layout");
        check(load_le32(disk.logical() + 458U) == outcome.layout.partition_sector_count,
              "format writes MBR sector count from layout");
    } else {
        const std::uint8_t* primary = disk.logical() + outcome.layout.sector_size;
        const std::uint8_t* backup = disk.logical() +
            outcome.layout.gpt_backup_header_lba * outcome.layout.sector_size;
        check(std::memcmp(primary, "EFI PART", 8U) == 0, "format writes primary GPT header");
        check(std::memcmp(backup, "EFI PART", 8U) == 0, "format writes backup GPT header");
        check(load_le32(primary + 88U) == load_le32(backup + 88U), "format writes matching GPT entries CRC");
        std::uint8_t header_copy[92];
        std::memcpy(header_copy, primary, sizeof(header_copy));
        std::memset(header_copy + 16U, 0, 4U);
        check(load_le32(primary + 16U) == independent_crc32(header_copy, sizeof(header_copy)),
              "format primary GPT header CRC");
        check(disk.byte_at(450U) == 0xEEU, "format writes protective MBR for GPT");
    }
}

void test_success_matrix_and_order()
{
    struct FsCase {
        mkfs_filesystem_kind kind;
        const char* name;
    };
    const FsCase fs_cases[] = {
        { MKFS_FILESYSTEM_FAT16, "fat16" },
        { MKFS_FILESYSTEM_FAT32, "fat32" },
        { MKFS_FILESYSTEM_EXFAT, "exfat" },
        { MKFS_FILESYSTEM_NTFS, "ntfs" }
    };
    const mkfs_partition_kind table_kinds[] = {
        MKFS_PARTITION_GPT,
        MKFS_PARTITION_MBR
    };

    for (const FsCase& fs : fs_cases) {
        for (mkfs_partition_kind table_kind : table_kinds) {
            const std::uint64_t size = 64ULL * kMiB;
            MemoryByteIO disk(size);
            disk.fill_logical(0xCCU);
            mkfs_format_request request = format_request(fs.kind, table_kind);
            mkfs_format_outcome outcome{};
            const mkfs_status status = mkfs_format_disk(disk.descriptor(), &request, &outcome);
            const std::string label = std::string(fs.name) + "/" +
                ((table_kind == MKFS_PARTITION_GPT) ? "gpt" : "mbr");
            check(status == MKFS_STATUS_OK, "format succeeds for " + label);
            check(outcome.failed_step == MKFS_FORMAT_STEP_NONE, "format success has no failed step for " + label);
            check(outcome.layout.kind == table_kind, "format outcome records table kind for " + label);
            check(outcome.layout.partition_size_bytes > 0U, "format outcome records partition size for " + label);
            check_expected_mbr_type(fs.kind, outcome.filesystem.mbr_partition_type);
            check_table_type_written(disk, request, outcome);
            check(disk.flush_count == 1U, "format flushes whole disk once for " + label);
            check(disk.guards_intact(), "format keeps provider guards intact for " + label);
            check(byteio_is_valid(disk.descriptor()) && disk.size() == size,
                  "format leaves borrowed disk ByteIO valid for " + label);

            const std::uint64_t begin = outcome.layout.partition_offset_bytes;
            const std::uint64_t end = begin + outcome.layout.partition_size_bytes;
            if (table_kind == MKFS_PARTITION_GPT) {
                const std::uint64_t entries_end_lba =
                    outcome.layout.gpt_primary_entries_lba + outcome.layout.gpt_entry_sectors;
                const std::uint64_t before_partition_start = entries_end_lba * outcome.layout.sector_size;
                const std::uint64_t before_partition_length =
                    outcome.layout.partition_offset_bytes - before_partition_start;
                check(disk.range_has_value(before_partition_start, before_partition_length, 0xCCU),
                      "format preserves gap before partition for " + label);
                const std::uint64_t after_partition_lba = outcome.layout.partition_last_lba + 1U;
                const std::uint64_t backup_entries_start =
                    outcome.layout.gpt_backup_entries_lba * outcome.layout.sector_size;
                check(after_partition_lba * outcome.layout.sector_size <= backup_entries_start &&
                          disk.range_has_value(after_partition_lba * outcome.layout.sector_size,
                                               backup_entries_start - (after_partition_lba * outcome.layout.sector_size),
                                               0xCCU),
                      "format preserves gap after partition for " + label);
            }

            std::size_t last_partition_write = 0U;
            bool saw_partition_write = false;
            bool saw_table_write = false;
            std::size_t first_table_write = disk.ops.size();
            std::size_t flush_index = disk.ops.size();
            std::size_t last_write_index = 0U;
            bool saw_write = false;
            bool all_success = true;
            for (std::size_t i = 0U; i < disk.ops.size(); ++i) {
                const ByteIoOp& op = disk.ops[i];
                if (op.status != BYTEIO_STATUS_OK) {
                    all_success = false;
                }
                if (op.kind == ByteIoOp::Flush) {
                    if (flush_index == disk.ops.size()) {
                        flush_index = i;
                    }
                    continue;
                }
                if ((op.kind != ByteIoOp::Write) && (op.kind != ByteIoOp::Fill)) {
                    continue;
                }
                if (op.length == 0U) {
                    continue;
                }
                saw_write = true;
                last_write_index = i;
                if (is_inside(op.offset, op.length, begin, end)) {
                    saw_partition_write = true;
                    last_partition_write = i;
                } else {
                    if (!saw_table_write) {
                        first_table_write = i;
                    }
                    saw_table_write = true;
                }
            }
            check(all_success, "successful format records only successful operations");
            check(saw_partition_write, "format writes partition content for " + label);
            check(saw_table_write, "format writes partition table for " + label);
            check(last_partition_write < first_table_write,
                  "format writes table only after partition content for " + label);
            check(saw_write && flush_index < disk.ops.size() && flush_index > last_write_index,
                  "format flushes after all writes for " + label);

            const std::uint8_t pattern[4] = { 9U, 8U, 7U, 6U };
            const std::uint64_t probe_offset = begin;
            check(byteio_write_at(disk.descriptor(), probe_offset, pattern, sizeof(pattern)) == BYTEIO_STATUS_OK,
                  "borrowed disk remains writable after format for " + label);
            check(std::memcmp(disk.logical() + probe_offset, pattern, sizeof(pattern)) == 0,
                  "borrowed disk reflects post-format write for " + label);
        }
    }
}

void test_planned_format_and_capacity_mismatch()
{
    const std::uint64_t size = 64ULL * kMiB;
    mkfs_format_request request = format_request(MKFS_FILESYSTEM_FAT16, MKFS_PARTITION_GPT);
    mkfs_partition_request partition_request{
        MKFS_PARTITION_GPT, request.sector_size, request.align_sectors
    };
    mkfs_partition_plan_handle* plan = NULL;

    check(mkfs_partition_plan_prepare(size, &partition_request, &plan) == MKFS_STATUS_OK,
          "prepares plan for planned format");
    check(plan != NULL, "prepared format plan handle exists");
    if (plan == NULL) {
        return;
    }
    const mkfs_partition_layout* plan_layout = mkfs_partition_plan_handle_layout(plan);
    check(plan_layout != NULL, "prepared format plan exposes layout");

    MemoryByteIO disk(size);
    disk.fill_logical(0xCCU);
    mkfs_format_outcome outcome{};
    check(mkfs_format_disk_with_plan(disk.descriptor(), &request, plan, &outcome) == MKFS_STATUS_OK,
          "formats with one immutable plan");
    check(outcome.failed_step == MKFS_FORMAT_STEP_NONE, "planned format success has no failed step");
    check(plan_layout != NULL &&
              std::memcmp(&outcome.layout, plan_layout, sizeof(outcome.layout)) == 0,
          "planned format outcome reuses the plan layout");
    check(disk.byte_at(510U) == 0x55U && disk.byte_at(511U) == 0xAAU && disk.flush_count == 1U,
          "planned format writes table and flushes once");
    check(disk.guards_intact(), "planned format keeps provider guards intact");

    MemoryByteIO second_disk(size);
    second_disk.fill_logical(0xCCU);
    mkfs_format_outcome second_outcome{};
    check(mkfs_format_disk_with_plan(second_disk.descriptor(), &request, plan, &second_outcome) == MKFS_STATUS_OK,
          "plan handle remains reusable after format");

    MemoryByteIO small_disk(32ULL * kMiB);
    small_disk.fill_logical(0xCCU);
    mkfs_format_outcome mismatch{};
    check(mkfs_format_disk_with_plan(small_disk.descriptor(), &request, plan, &mismatch) == MKFS_STATUS_LAYOUT_ERROR,
          "planned format rejects actual disk capacity different from preflight plan");
    check(mismatch.failed_step == MKFS_FORMAT_STEP_PLAN,
          "planned format capacity mismatch reports plan step");
    check(mismatch.layout.disk_size_bytes == 0U, "capacity mismatch leaves outcome layout empty");
    check(small_disk.count_ops(ByteIoOp::Write) == 0U &&
              small_disk.count_ops(ByteIoOp::Fill) == 0U &&
              small_disk.flush_count == 0U &&
              small_disk.range_has_value(0U, 32ULL * kMiB, 0xCCU),
          "planned format capacity mismatch performs no disk writes or flush");
    check(small_disk.guards_intact(), "planned capacity mismatch keeps provider guards intact");

    MemoryByteIO mismatch_request_disk(size);
    mismatch_request_disk.fill_logical(0xCCU);
    mkfs_format_request wrong_request = format_request(MKFS_FILESYSTEM_FAT16, MKFS_PARTITION_MBR);
    mkfs_format_outcome wrong_outcome{};
    check(mkfs_format_disk_with_plan(mismatch_request_disk.descriptor(), &wrong_request, plan, &wrong_outcome) ==
              MKFS_STATUS_LAYOUT_ERROR,
          "planned format rejects request geometry different from plan");
    check(wrong_outcome.failed_step == MKFS_FORMAT_STEP_PLAN,
          "planned request mismatch reports plan step");
    check(mismatch_request_disk.count_ops(ByteIoOp::Write) == 0U &&
              mismatch_request_disk.flush_count == 0U,
          "planned request mismatch performs no disk writes or flush");
    check(mkfs_format_disk_with_plan(disk.descriptor(), &request, NULL, &outcome) ==
              MKFS_STATUS_INVALID_ARGUMENT,
          "planned format rejects null plan");

    mkfs_partition_plan_destroy(plan);
}

void test_layout_outcomes_and_step_failures()
{
    const std::uint64_t size = 64ULL * kMiB;
    mkfs_format_outcome outcome{};
    mkfs_format_request request = format_request(MKFS_FILESYSTEM_FAT16, MKFS_PARTITION_GPT);

    MemoryByteIO disk(size);
    disk.fill_logical(0xCCU);
    check(mkfs_format_disk(nullptr, &request, &outcome) == MKFS_STATUS_INVALID_ARGUMENT,
          "format rejects null disk");
    check(mkfs_format_disk(disk.descriptor(), nullptr, &outcome) == MKFS_STATUS_INVALID_ARGUMENT,
          "format rejects null request");
    check(mkfs_format_disk(disk.descriptor(), &request, nullptr) == MKFS_STATUS_INVALID_ARGUMENT,
          "format rejects null outcome");
    byteio invalid_io{};
    check(mkfs_format_disk(&invalid_io, &request, &outcome) == MKFS_STATUS_INVALID_ARGUMENT,
          "format rejects invalid disk ByteIO");
    check(disk.count_ops(ByteIoOp::Write) == 0U && disk.flush_count == 0U,
          "invalid argument rejection does not touch disk");

    MemoryByteIO unaligned(size + 1U);
    unaligned.fill_logical(0xCCU);
    check(mkfs_format_disk(unaligned.descriptor(), &request, &outcome) == MKFS_STATUS_LAYOUT_ERROR,
          "format plan failure returns layout error");
    check(outcome.failed_step == MKFS_FORMAT_STEP_PLAN, "format plan failure reports plan step");
    check(outcome.layout.disk_size_bytes == 0U, "failed plan leaves layout empty");
    check(unaligned.count_ops(ByteIoOp::Write) == 0U && unaligned.flush_count == 0U,
          "plan failure performs no writes or flush");

    MemoryByteIO small_disk(16ULL * kMiB);
    small_disk.fill_logical(0xCCU);
    request = format_request(MKFS_FILESYSTEM_NTFS, MKFS_PARTITION_GPT);
    check(mkfs_format_disk(small_disk.descriptor(), &request, &outcome) == MKFS_STATUS_INVALID_ARGUMENT,
          "format NTFS validation failure returns invalid argument");
    check(outcome.failed_step == MKFS_FORMAT_STEP_VALIDATE, "format NTFS validation reports validate step");
    check(outcome.layout.disk_size_bytes == 16ULL * kMiB, "validation failure retains planned layout");
    check(small_disk.range_has_value(0U, 16ULL * kMiB, 0xCCU),
          "validation failure leaves disk untouched");
    check(small_disk.count_ops(ByteIoOp::Write) == 0U && small_disk.flush_count == 0U,
          "validation failure performs no writes or flush");

    MemoryByteIO invalid_fs(size);
    request = format_request(MKFS_FILESYSTEM_INVALID, MKFS_PARTITION_GPT);
    check(mkfs_format_disk(invalid_fs.descriptor(), &request, &outcome) == MKFS_STATUS_INVALID_ARGUMENT,
          "format rejects invalid filesystem kind");
    check(outcome.failed_step == MKFS_FORMAT_STEP_VALIDATE, "invalid filesystem reports validate step");
    check(invalid_fs.count_ops(ByteIoOp::Write) == 0U && invalid_fs.flush_count == 0U,
          "invalid filesystem performs no writes");
}

void test_format_failure_does_not_write_table()
{
    const std::uint64_t size = 64ULL * kMiB;
    const mkfs_partition_kind table_kinds[] = { MKFS_PARTITION_GPT, MKFS_PARTITION_MBR };
    for (mkfs_partition_kind table_kind : table_kinds) {
        MemoryByteIO disk(size);
        disk.fill_logical(0xCCU);
        disk.read_only = true;
        mkfs_format_request request = format_request(MKFS_FILESYSTEM_FAT32, table_kind);
        mkfs_format_outcome outcome{};
        check(mkfs_format_disk(disk.descriptor(), &request, &outcome) == MKFS_STATUS_UNSUPPORTED,
              "read-only format failure reports unsupported");
        check(outcome.failed_step == MKFS_FORMAT_STEP_FORMAT_PARTITION,
              "read-only format failure reports format-partition step");
        check(outcome.layout.partition_size_bytes > 0U, "format failure retains layout");
        check(disk.flush_count == 0U, "format failure does not flush whole disk");
        check(disk.range_has_value(0U, size, 0xCCU), "format failure leaves whole disk unchanged");
        const std::uint64_t begin = outcome.layout.partition_offset_bytes;
        const std::uint64_t end = begin + outcome.layout.partition_size_bytes;
        check(!disk.has_successful_write_outside(begin, end), "format failure never writes table region");
        check(disk.range_has_value(0U, begin, 0xCCU), "format failure preserves prefix before partition");
        check(disk.range_has_value(end, size - end, 0xCCU), "format failure preserves suffix after partition");
        check(disk.guards_intact(), "format failure keeps provider guards intact");
        disk.read_only = false;
        const std::uint8_t value = 0x5AU;
        check(byteio_write_at(disk.descriptor(), 0U, &value, 1U) == BYTEIO_STATUS_OK &&
                  disk.byte_at(0U) == value,
              "borrowed disk remains usable after format failure");
    }

    MemoryByteIO fill_fail(size);
    fill_fail.fill_logical(0xCCU);
    fill_fail.fail_fill = true;
    mkfs_format_request request = format_request(MKFS_FILESYSTEM_EXFAT, MKFS_PARTITION_GPT);
    mkfs_format_outcome outcome{};
    check(mkfs_format_disk(fill_fail.descriptor(), &request, &outcome) == MKFS_STATUS_IO_ERROR,
          "fill failure during format returns IO error");
    check(outcome.failed_step == MKFS_FORMAT_STEP_FORMAT_PARTITION,
          "fill failure reports format-partition step");
    check(fill_fail.flush_count == 0U, "fill failure does not flush whole disk");
    check(fill_fail.range_has_value(0U, outcome.layout.partition_offset_bytes, 0xCCU),
          "fill failure leaves table prefix untouched");
    check(!fill_fail.has_successful_write_outside(outcome.layout.partition_offset_bytes,
                                                  outcome.layout.partition_offset_bytes +
                                                      outcome.layout.partition_size_bytes),
          "fill failure never writes table region");
}

void test_table_write_failure()
{
    const std::uint64_t size = 64ULL * kMiB;
    const mkfs_partition_kind table_kinds[] = { MKFS_PARTITION_GPT, MKFS_PARTITION_MBR };
    for (mkfs_partition_kind table_kind : table_kinds) {
        MemoryByteIO disk(size);
        disk.fill_logical(0xCCU);
        mkfs_format_request request = format_request(MKFS_FILESYSTEM_FAT16, table_kind);
        mkfs_partition_request plan_request{table_kind, request.sector_size, request.align_sectors};
        mkfs_partition_layout expected_layout{};
        check(mkfs_partition_plan(size, &plan_request, &expected_layout) == MKFS_STATUS_OK,
              "plans layout for table failure injection");
        disk.write_hook = [&](std::uint64_t offset, std::uint64_t, const void*) {
            if (offset < expected_layout.partition_offset_bytes) {
                return BYTEIO_STATUS_IO_ERROR;
            }
            return BYTEIO_STATUS_OK;
        };
        mkfs_format_outcome outcome{};
        check(mkfs_format_disk(disk.descriptor(), &request, &outcome) == MKFS_STATUS_IO_ERROR,
              "table write failure returns IO error");
        check(outcome.failed_step == MKFS_FORMAT_STEP_WRITE_PARTITION_TABLE,
              "table write failure reports write-table step");
        check(disk.flush_count == 0U, "table write failure does not flush whole disk");
        check(disk.byte_at(510U) == 0xCCU, "failed first table write leaves table sector untouched");
        check(!disk.range_has_value(outcome.layout.partition_offset_bytes,
                                    outcome.layout.partition_size_bytes,
                                    0xCCU),
              "successful partition format remains visible before table failure");
        check(disk.guards_intact(), "table write failure keeps provider guards intact");
        disk.write_hook = nullptr;
        check(byteio_flush(disk.descriptor()) == BYTEIO_STATUS_OK,
              "borrowed disk remains usable after table failure");
    }

    MemoryByteIO disk(size);
    disk.fill_logical(0xCCU);
    mkfs_format_request request = format_request(MKFS_FILESYSTEM_FAT32, MKFS_PARTITION_GPT);
    mkfs_partition_request plan_request{
        MKFS_PARTITION_GPT, request.sector_size, request.align_sectors
    };
    mkfs_partition_layout expected_layout{};
    check(mkfs_partition_plan(size, &plan_request, &expected_layout) == MKFS_STATUS_OK,
          "plans GPT layout for late table failure");
    const std::uint64_t backup_header_offset =
        expected_layout.gpt_backup_header_lba * expected_layout.sector_size;
    disk.write_hook = [&](std::uint64_t offset, std::uint64_t, const void*) {
        return (offset == backup_header_offset) ? BYTEIO_STATUS_IO_ERROR : BYTEIO_STATUS_OK;
    };
    mkfs_format_outcome outcome{};
    check(mkfs_format_disk(disk.descriptor(), &request, &outcome) == MKFS_STATUS_IO_ERROR,
          "late GPT table write failure returns IO error");
    check(outcome.failed_step == MKFS_FORMAT_STEP_WRITE_PARTITION_TABLE,
          "late GPT table write failure reports write-table step");
    check(disk.flush_count == 0U, "late GPT table write failure does not flush whole disk");
    check(std::memcmp(disk.logical() + expected_layout.sector_size, "EFI PART", 8U) == 0,
          "partial GPT table writes remain observable without rollback promise");
    check(disk.range_has_value(backup_header_offset, expected_layout.sector_size, 0xCCU),
          "failed backup GPT header write leaves its sector untouched");
}

void test_disk_flush_failure()
{
    const std::uint64_t size = 64ULL * kMiB;
    MemoryByteIO disk(size);
    disk.fill_logical(0xCCU);
    disk.fail_flush = true;
    mkfs_format_request request = format_request(MKFS_FILESYSTEM_NTFS, MKFS_PARTITION_GPT);
    mkfs_format_outcome outcome{};
    check(mkfs_format_disk(disk.descriptor(), &request, &outcome) == MKFS_STATUS_IO_ERROR,
          "whole-disk flush failure returns IO error");
    check(outcome.failed_step == MKFS_FORMAT_STEP_FLUSH_DISK,
          "whole-disk flush failure reports flush step");
    check(outcome.failed_step != MKFS_FORMAT_STEP_FORMAT_PARTITION &&
              outcome.failed_step != MKFS_FORMAT_STEP_WRITE_PARTITION_TABLE,
          "flush failure is distinguishable from earlier steps");
    check(disk.flush_count == 1U, "whole-disk flush is attempted once");
    check(std::memcmp(disk.logical() + outcome.layout.sector_size, "EFI PART", 8U) == 0,
          "flush failure leaves written table observable without rollback promise");
    check(disk.guards_intact(), "flush failure keeps provider guards intact");
    disk.fail_flush = false;
    disk.flush_hook = []() { return BYTEIO_STATUS_UNSUPPORTED; };
    check(mkfs_format_disk(disk.descriptor(), &request, &outcome) == MKFS_STATUS_UNSUPPORTED,
          "flush unsupported status maps to unsupported");
    check(outcome.failed_step == MKFS_FORMAT_STEP_FLUSH_DISK,
          "flush unsupported reports flush step");
    disk.flush_hook = nullptr;
    check(byteio_flush(disk.descriptor()) == BYTEIO_STATUS_OK,
          "borrowed disk remains usable after flush failure");
}

} // namespace

int main()
{
    test_success_matrix_and_order();
    test_planned_format_and_capacity_mismatch();
    test_layout_outcomes_and_step_failures();
    test_format_failure_does_not_write_table();
    test_table_write_failure();
    test_disk_flush_failure();
    return test_report();
}
