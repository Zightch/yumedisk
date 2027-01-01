#include "test_util.h"
#include "memory_byteio.h"

#include <mkfs/filesystem.h>
#include <mkfs/partition.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;

mkfs_filesystem_request fs_request(
    mkfs_filesystem_kind kind,
    std::uint64_t start_lba = 40U,
    std::uint32_t sector_size = 512U,
    std::uint32_t align_sectors = 8U)
{
    mkfs_filesystem_request request{};
    request.kind = kind;
    request.sector_size = sector_size;
    request.align_sectors = align_sectors;
    request.partition_start_lba = start_lba;
    return request;
}

std::uint32_t exfat_checksum(const std::uint8_t* bytes, std::uint16_t sector_size)
{
    std::uint32_t checksum = 0U;
    const std::uint32_t count = static_cast<std::uint32_t>(sector_size) * 11U;
    for (std::uint32_t index = 0U; index < count; ++index) {
        if ((index == 106U) || (index == 107U) || (index == 112U)) {
            continue;
        }
        checksum = ((checksum & 1U) ? 0x80000000U : 0U) + (checksum >> 1U) + bytes[index];
    }
    return checksum;
}

bool check_fat_boot(
    mkfs_filesystem_kind kind,
    MemoryByteIO& disk,
    const mkfs_filesystem_request& request,
    std::uint64_t expected_total_sectors)
{
    const std::uint8_t* boot = disk.logical();
    const bool is_fat32 = (kind == MKFS_FILESYSTEM_FAT32);
    const std::uint32_t root_entries = load_le16(boot + 17U);
    const std::uint32_t fats = boot[16];
    const std::uint32_t reserved = load_le16(boot + 14U);
    const std::uint32_t spc = boot[13];
    std::uint64_t total = load_le16(boot + 19U);
    if (total == 0U) {
        total = load_le32(boot + 32U);
    }

    check(boot[0] == 0xEBU && boot[2] == 0x90U, "FAT jump instruction");
    check(std::memcmp(boot + 3U, "MSDOS5.0", 8U) == 0, "FAT OEM name");
    check(load_le16(boot + 11U) == request.sector_size, "FAT bytes per sector");
    check(spc > 0U, "FAT sectors per cluster nonzero");
    check(reserved > 0U && fats == 2U, "FAT reserved sectors and FAT count");
    check(root_entries == (is_fat32 ? 0U : 512U), "FAT root entry count");
    check(total == expected_total_sectors, "FAT total sectors uses partition ByteIO length");
    check(boot[21] == 0xF8U, "FAT media descriptor");
    check(load_le32(boot + 28U) == static_cast<std::uint32_t>(request.partition_start_lba), "FAT hidden sectors");
    check(boot[510] == 0x55U && boot[511] == 0xAAU, "FAT boot signature");
    if (is_fat32) {
        const std::uint32_t fat_sectors = load_le32(boot + 36U);
        check(fat_sectors > 0U, "FAT32 FAT size");
        check(std::memcmp(boot + 82U, "FAT32   ", 8U) == 0, "FAT32 filesystem type");
        const std::size_t fsinfo_offset = request.sector_size;
        check(load_le32(boot + fsinfo_offset + 0U) == 0x41615252U &&
                  load_le32(boot + fsinfo_offset + 484U) == 0x61417272U,
              "FAT32 FSInfo signatures");
        check(boot[fsinfo_offset + 510U] == 0x55U && boot[fsinfo_offset + 511U] == 0xAAU, "FAT32 FSInfo signature");
        check(std::memcmp(boot + (request.sector_size * 6U), boot, request.sector_size) == 0,
              "FAT32 backup boot sector matches");
        check(std::memcmp(boot + (request.sector_size * 7U), boot + request.sector_size, request.sector_size) == 0,
              "FAT32 backup FSInfo matches");
        check((reserved + (fats * fat_sectors)) % request.align_sectors == 0U,
              "FAT32 data area respects alignment");
    } else {
        const std::uint32_t fat_sectors = load_le16(boot + 22U);
        const std::uint32_t root_dir_sectors = ((root_entries * 32U) + (request.sector_size - 1U)) / request.sector_size;
        check(fat_sectors > 0U, "FAT16 FAT size");
        check(root_dir_sectors > 0U, "FAT16 root directory sectors");
        check(std::memcmp(boot + 54U, "FAT16   ", 8U) == 0, "FAT16 filesystem type");
        const std::uint64_t data_first = reserved + (fats * fat_sectors) + root_dir_sectors;
        if (request.align_sectors > 1U) {
            check((data_first % request.align_sectors) == 0U, "FAT16 data area respects alignment");
        }
    }
    const std::uint64_t fat_offset = static_cast<std::uint64_t>(reserved) * request.sector_size;
    if (is_fat32) {
        check(load_le32(disk.logical() + fat_offset) == 0x0FFFFFF8U, "FAT32 FAT first entry");
        check(load_le32(disk.logical() + fat_offset + 4U) == 0x0FFFFFFFU, "FAT32 FAT second entry");
    } else {
        check(load_le16(disk.logical() + fat_offset) == 0xFFF8U, "FAT16 FAT first entry");
        check(load_le16(disk.logical() + fat_offset + 2U) == 0xFFFFU, "FAT16 FAT second entry");
    }
    return true;
}

void check_exfat_boot(MemoryByteIO& disk, const mkfs_filesystem_request& request, std::uint64_t total_sectors)
{
    const std::uint8_t* boot = disk.logical();
    check(boot[0] == 0xEBU && boot[1] == 0x76U && boot[2] == 0x90U, "exFAT jump instruction");
    check(std::memcmp(boot + 3U, "EXFAT   ", 8U) == 0, "exFAT filesystem name");
    check(load_le64(boot + 64U) == request.partition_start_lba, "exFAT 64-bit partition offset");
    check(load_le64(boot + 72U) == total_sectors, "exFAT volume length");
    const std::uint32_t fat_offset = load_le32(boot + 80U);
    const std::uint32_t fat_length = load_le32(boot + 84U);
    const std::uint32_t cluster_heap_offset = load_le32(boot + 88U);
    check(fat_offset > 0U && (fat_offset % request.align_sectors) == 0U, "exFAT FAT offset respects alignment");
    check(fat_length > 0U, "exFAT FAT length");
    check(cluster_heap_offset > fat_offset && (cluster_heap_offset % request.align_sectors) == 0U,
          "exFAT cluster heap respects alignment");
    check(load_le32(boot + 92U) >= 3U, "exFAT cluster count");
    check(load_le16(boot + 104U) == 0x0100U, "exFAT revision 1.0");
    std::uint8_t sector_shift = 0U;
    while ((std::uint32_t{ 1U } << sector_shift) != request.sector_size) {
        ++sector_shift;
    }
    check(boot[108] == sector_shift, "exFAT bytes-per-sector shift");
    check(boot[109] < 26U, "exFAT sectors-per-cluster shift");
    check(boot[110] == 1U, "exFAT FAT count");
    check(boot[510] == 0x55U && boot[511] == 0xAAU, "exFAT boot signature");
    for (std::uint32_t sector = 1U; sector <= 8U; ++sector) {
        const std::uint8_t* extended = boot + (static_cast<std::size_t>(sector) * request.sector_size);
        check(extended[request.sector_size - 2U] == 0x55U && extended[request.sector_size - 1U] == 0xAAU,
              "exFAT extended boot sector signature");
    }
    const std::uint32_t checksum = exfat_checksum(boot, static_cast<std::uint16_t>(request.sector_size));
    const std::uint8_t* checksum_sector = boot + (11U * request.sector_size);
    check(load_le32(checksum_sector) == checksum && load_le32(checksum_sector + 4U) == checksum,
          "exFAT boot checksum sector");
    check(std::memcmp(boot + (12U * request.sector_size), boot, 12U * request.sector_size) == 0,
          "exFAT backup boot region matches");
}

void check_ntfs_boot(
    MemoryByteIO& disk,
    const mkfs_filesystem_request& request,
    std::uint64_t total_sectors)
{
    const std::uint8_t* boot = disk.logical();
    const std::uint32_t spc = boot[13];
    const std::uint64_t cluster_size = static_cast<std::uint64_t>(spc) * request.sector_size;
    check(boot[0] == 0xEBU && boot[1] == 0x52U && boot[2] == 0x90U, "NTFS jump instruction");
    check(std::memcmp(boot + 3U, "NTFS    ", 8U) == 0, "NTFS filesystem name");
    check(load_le16(boot + 11U) == request.sector_size, "NTFS bytes per sector");
    check(spc == (4096U / request.sector_size), "NTFS sectors per cluster");
    check(load_le32(boot + 28U) == static_cast<std::uint32_t>(request.partition_start_lba), "NTFS hidden sectors");
    check(load_le64(boot + 40U) == total_sectors - 1U, "NTFS total sectors excludes backup sector");
    const std::uint64_t mft_lcn = load_le64(boot + 48U);
    const std::uint64_t mftmirr_lcn = load_le64(boot + 56U);
    check(mft_lcn > 0U && mftmirr_lcn > 0U, "NTFS MFT locations populated");
    check(boot[64] != 0 && boot[68] != 0, "NTFS record/index size codes");
    check(load_le64(boot + 72U) != 0U, "NTFS volume serial populated");
    check(boot[request.sector_size - 2U] == 0x55U && boot[request.sector_size - 1U] == 0xAAU,
          "NTFS boot signature at logical sector end");
    const std::uint64_t last_offset = (total_sectors - 1U) * request.sector_size;
    check(std::memcmp(disk.logical() + last_offset, boot, request.sector_size) == 0,
          "NTFS backup boot sector matches");
    const std::uint64_t mft_offset = mft_lcn * cluster_size;
    check(mft_offset + 4U <= disk.size() && std::memcmp(disk.logical() + mft_offset, "FILE", 4U) == 0,
          "NTFS MFT record starts with FILE signature");
}

void test_filesystem_boots_and_geometry()
{
    struct Case {
        mkfs_filesystem_kind kind;
        const char* name;
        std::uint8_t mbr_type;
    };
    const Case cases[] = {
        { MKFS_FILESYSTEM_FAT16, "fat16", 0x0EU },
        { MKFS_FILESYSTEM_FAT32, "fat32", 0x0CU },
        { MKFS_FILESYSTEM_EXFAT, "exfat", 0x07U },
        { MKFS_FILESYSTEM_NTFS, "ntfs", 0x07U }
    };

    for (const Case& item : cases) {
        const std::uint64_t size = 64ULL * kMiB;
        MemoryByteIO disk(size);
        disk.fill_logical(0xCCU);
        mkfs_filesystem_request request = fs_request(item.kind, 40U, 512U, 8U);
        mkfs_filesystem_result result{};
        check(mkfs_filesystem_format(disk.descriptor(), &request, &result) == MKFS_STATUS_OK,
              std::string("formats ") + item.name);
        check(result.mbr_partition_type == item.mbr_type, std::string("MBR type for ") + item.name);
        check(disk.flush_count == 0U, std::string("formatter does not flush for ") + item.name);
        check(disk.guards_intact(), std::string("formatter keeps provider guards for ") + item.name);
        check(byteio_is_valid(disk.descriptor()) && disk.size() == size,
              std::string("formatter leaves borrowed ByteIO intact for ") + item.name);

        if ((item.kind == MKFS_FILESYSTEM_FAT16) || (item.kind == MKFS_FILESYSTEM_FAT32)) {
            check_fat_boot(item.kind, disk, request, size / request.sector_size);
        } else if (item.kind == MKFS_FILESYSTEM_EXFAT) {
            check_exfat_boot(disk, request, size / request.sector_size);
        } else {
            check_ntfs_boot(disk, request, size / request.sector_size);
        }
    }
}

void test_partition_view_sentinels()
{
    const std::uint64_t disk_size = 64ULL * kMiB;
    mkfs_partition_request partition_request{};
    partition_request.kind = MKFS_PARTITION_GPT;
    partition_request.sector_size = 512U;
    partition_request.align_sectors = 8U;
    mkfs_partition_layout layout{};
    check(mkfs_partition_plan(disk_size, &partition_request, &layout) == MKFS_STATUS_OK,
          "plans GPT for formatter sentinel test");

    const mkfs_filesystem_kind kinds[] = {
        MKFS_FILESYSTEM_FAT16,
        MKFS_FILESYSTEM_FAT32,
        MKFS_FILESYSTEM_EXFAT,
        MKFS_FILESYSTEM_NTFS
    };
    for (mkfs_filesystem_kind kind : kinds) {
        MemoryByteIO disk(disk_size);
        disk.fill_logical(0xCCU);
        mkfs_partition_io partition{};
        check(mkfs_partition_open(disk.descriptor(), &layout, &partition) == MKFS_STATUS_OK,
              "opens partition view for formatter sentinel test");
        const std::uint64_t begin = layout.partition_offset_bytes;
        const std::uint64_t end = begin + layout.partition_size_bytes;
        mkfs_filesystem_request request = fs_request(
            kind,
            layout.partition_first_lba,
            layout.sector_size,
            layout.align_sectors);
        mkfs_filesystem_result result{};
        check(mkfs_filesystem_format(&partition.io, &request, &result) == MKFS_STATUS_OK,
              std::string("formats partition view for ") + mkfs_filesystem_name(kind));
        check(partition.io.size_bytes == layout.partition_size_bytes,
              std::string("formatter keeps partition length for ") + mkfs_filesystem_name(kind));
        check(disk.range_has_value(0U, begin, 0xCCU),
              std::string("sentinel before partition remains for ") + mkfs_filesystem_name(kind));
        check(disk.range_has_value(end, disk_size - end, 0xCCU),
              std::string("sentinel after partition remains for ") + mkfs_filesystem_name(kind));
        check(!disk.has_successful_write_outside(begin, end),
              std::string("formatter never writes outside partition for ") + mkfs_filesystem_name(kind));
        check(disk.count_ops(ByteIoOp::Flush) == 0U,
              std::string("formatter does not flush partition for ") + mkfs_filesystem_name(kind));
        check(disk.guards_intact(),
              std::string("formatter sentinel guards remain for ") + mkfs_filesystem_name(kind));
        mkfs_partition_close(&partition);
        check(disk.guards_intact(), std::string("partition close keeps disk intact for ") + mkfs_filesystem_name(kind));
    }
}

void test_start_lba_and_field_widths()
{
    const std::uint64_t size = 64ULL * kMiB;

    MemoryByteIO fat16(size);
    mkfs_filesystem_request request = fs_request(MKFS_FILESYSTEM_FAT16, 0x12345678ULL);
    mkfs_filesystem_result result{};
    check(mkfs_filesystem_format(fat16.descriptor(), &request, &result) == MKFS_STATUS_OK, "FAT16 formats 32-bit start LBA");
    check(load_le32(fat16.logical() + 28U) == 0x12345678U, "FAT16 preserves 32-bit hidden sectors");

    MemoryByteIO fat32(size);
    request = fs_request(MKFS_FILESYSTEM_FAT32, 0x12345678ULL);
    check(mkfs_filesystem_format(fat32.descriptor(), &request, &result) == MKFS_STATUS_OK, "FAT32 formats 32-bit start LBA");
    check(load_le32(fat32.logical() + 28U) == 0x12345678U, "FAT32 preserves 32-bit hidden sectors");

    MemoryByteIO ntfs(size);
    request = fs_request(MKFS_FILESYSTEM_NTFS, 0xABCDEF01ULL);
    check(mkfs_filesystem_format(ntfs.descriptor(), &request, &result) == MKFS_STATUS_OK, "NTFS formats 32-bit start LBA");
    check(load_le32(ntfs.logical() + 28U) == 0xABCDEF01U, "NTFS preserves 32-bit hidden sectors");

    MemoryByteIO exfat(size);
    const std::uint64_t exfat_start = 0x100000001ULL;
    request = fs_request(MKFS_FILESYSTEM_EXFAT, exfat_start);
    check(mkfs_filesystem_format(exfat.descriptor(), &request, &result) == MKFS_STATUS_OK, "exFAT formats 64-bit start LBA");
    check(load_le64(exfat.logical() + 64U) == exfat_start, "exFAT preserves 64-bit partition offset");

    const mkfs_filesystem_kind narrow_kinds[] = {
        MKFS_FILESYSTEM_FAT16,
        MKFS_FILESYSTEM_FAT32,
        MKFS_FILESYSTEM_NTFS
    };
    for (mkfs_filesystem_kind kind : narrow_kinds) {
        MemoryByteIO disk(size);
        disk.fill_logical(0xCCU);
        request = fs_request(kind, 0x100000000ULL);
        check(mkfs_filesystem_format(disk.descriptor(), &request, &result) == MKFS_STATUS_LAYOUT_ERROR,
              std::string("rejects truncated start LBA for ") + mkfs_filesystem_name(kind));
        check(disk.range_has_value(0U, size, 0xCCU),
              std::string("rejected start LBA leaves disk untouched for ") + mkfs_filesystem_name(kind));
        check(disk.count_ops(ByteIoOp::Write) == 0U && disk.count_ops(ByteIoOp::Fill) == 0U,
              std::string("rejected start LBA performs no writes for ") + mkfs_filesystem_name(kind));
        check(disk.guards_intact(), "rejected start LBA keeps guards intact");
    }
}

void test_sector_size_alignment_and_rejections()
{
    const std::uint64_t size = 64ULL * kMiB;
    mkfs_filesystem_result result{};

    for (std::uint32_t sector_size : { 512U, 4096U }) {
        MemoryByteIO fat16(size);
        mkfs_filesystem_request request = fs_request(MKFS_FILESYSTEM_FAT16, 40U, sector_size, 8U);
        check(mkfs_filesystem_format(fat16.descriptor(), &request, &result) == MKFS_STATUS_OK,
              "FAT16 formats at logical sector size");
        check_fat_boot(MKFS_FILESYSTEM_FAT16, fat16, request, size / sector_size);

        const std::uint64_t fat32_size = (sector_size == 4096U) ? (300ULL * kMiB) : size;
        MemoryByteIO fat32(fat32_size);
        request = fs_request(MKFS_FILESYSTEM_FAT32, 40U, sector_size, 8U);
        check(mkfs_filesystem_format(fat32.descriptor(), &request, &result) == MKFS_STATUS_OK,
              "FAT32 formats at logical sector size");
        check_fat_boot(MKFS_FILESYSTEM_FAT32, fat32, request, fat32_size / sector_size);

        MemoryByteIO exfat(size);
        request = fs_request(MKFS_FILESYSTEM_EXFAT, 40U, sector_size, 8U);
        check(mkfs_filesystem_format(exfat.descriptor(), &request, &result) == MKFS_STATUS_OK,
              "exFAT formats at logical sector size");
        check_exfat_boot(exfat, request, size / sector_size);

        MemoryByteIO ntfs(size);
        request = fs_request(MKFS_FILESYSTEM_NTFS, 40U, sector_size, 8U);
        check(mkfs_filesystem_format(ntfs.descriptor(), &request, &result) == MKFS_STATUS_OK,
              "NTFS formats at logical sector size");
        check_ntfs_boot(ntfs, request, size / sector_size);
    }

    MemoryByteIO invalid_disk(size);
    mkfs_filesystem_request base = fs_request(MKFS_FILESYSTEM_FAT16);
    check(mkfs_filesystem_format(invalid_disk.descriptor(), nullptr, &result) == MKFS_STATUS_INVALID_ARGUMENT,
          "formatter rejects null request");
    check(mkfs_filesystem_format(invalid_disk.descriptor(), &base, nullptr) == MKFS_STATUS_INVALID_ARGUMENT,
          "formatter rejects null result");
    byteio invalid_io{};
    check(mkfs_filesystem_format(&invalid_io, &base, &result) == MKFS_STATUS_INVALID_ARGUMENT,
          "formatter rejects invalid ByteIO");
    base.kind = MKFS_FILESYSTEM_INVALID;
    check(mkfs_filesystem_format(invalid_disk.descriptor(), &base, &result) == MKFS_STATUS_INVALID_ARGUMENT,
          "formatter rejects invalid filesystem kind");
    base = fs_request(MKFS_FILESYSTEM_FAT16, 40U, 1000U, 8U);
    check(mkfs_filesystem_format(invalid_disk.descriptor(), &base, &result) == MKFS_STATUS_INVALID_ARGUMENT,
          "formatter rejects non-power-of-two sector size");
    base = fs_request(MKFS_FILESYSTEM_FAT16, 40U, 256U, 8U);
    check(mkfs_filesystem_format(invalid_disk.descriptor(), &base, &result) == MKFS_STATUS_INVALID_ARGUMENT,
          "formatter rejects sector size below 512");
    base = fs_request(MKFS_FILESYSTEM_FAT16, 40U, 512U, 0U);
    check(mkfs_filesystem_format(invalid_disk.descriptor(), &base, &result) == MKFS_STATUS_INVALID_ARGUMENT,
          "formatter rejects zero alignment");

    MemoryByteIO empty_disk(0U);
    base = fs_request(MKFS_FILESYSTEM_FAT16);
    check(mkfs_filesystem_format(empty_disk.descriptor(), &base, &result) == MKFS_STATUS_LAYOUT_ERROR,
          "formatter rejects zero-length partition");
    MemoryByteIO unaligned_disk(size + 1U);
    check(mkfs_filesystem_format(unaligned_disk.descriptor(), &base, &result) == MKFS_STATUS_LAYOUT_ERROR,
          "formatter rejects partition length not aligned to sector size");

    for (std::uint32_t ntfs_sector : { 1024U, 2048U }) {
        MemoryByteIO disk(size);
        disk.fill_logical(0xCCU);
        base = fs_request(MKFS_FILESYSTEM_NTFS, 40U, ntfs_sector, 8U);
        check(mkfs_filesystem_format(disk.descriptor(), &base, &result) == MKFS_STATUS_INVALID_ARGUMENT,
              "NTFS rejects unsupported logical sector size");
        check(disk.range_has_value(0U, size, 0xCCU), "NTFS sector rejection leaves disk untouched");
        check(disk.count_ops(ByteIoOp::Write) == 0U && disk.count_ops(ByteIoOp::Fill) == 0U,
              "NTFS sector rejection performs no writes");
    }

    struct SmallCase {
        mkfs_filesystem_kind kind;
        std::uint64_t size;
        const char* name;
    };
    const SmallCase small_cases[] = {
        { MKFS_FILESYSTEM_FAT16, 1ULL * kMiB, "FAT16" },
        { MKFS_FILESYSTEM_FAT32, 16ULL * kMiB, "FAT32" },
        { MKFS_FILESYSTEM_EXFAT, 8ULL * 1024ULL, "exFAT" },
        { MKFS_FILESYSTEM_NTFS, 512ULL * 1024ULL, "NTFS" }
    };
    for (const SmallCase& item : small_cases) {
        MemoryByteIO disk(item.size);
        disk.fill_logical(0xCCU);
        base = fs_request(item.kind);
        check(mkfs_filesystem_format(disk.descriptor(), &base, &result) == MKFS_STATUS_LAYOUT_ERROR,
              std::string("rejects too-small capacity for ") + item.name);
        check(disk.range_has_value(0U, item.size, 0xCCU),
              std::string("too-small rejection leaves disk untouched for ") + item.name);
        check(disk.count_ops(ByteIoOp::Write) == 0U && disk.count_ops(ByteIoOp::Fill) == 0U,
              std::string("too-small rejection performs no writes for ") + item.name);
    }

    check(mkfs_filesystem_validate_image_size(MKFS_FILESYSTEM_NTFS, 16ULL * kMiB) == MKFS_STATUS_INVALID_ARGUMENT,
          "NTFS whole-image validation rejects below 64 MiB");
    check(mkfs_filesystem_validate_image_size(MKFS_FILESYSTEM_NTFS, 64ULL * kMiB) == MKFS_STATUS_OK,
          "NTFS whole-image validation accepts 64 MiB");
    check(mkfs_filesystem_validate_image_size(MKFS_FILESYSTEM_FAT16, 16ULL * kMiB) == MKFS_STATUS_OK,
          "non-NTFS whole-image validation accepts small image");
    check(mkfs_filesystem_validate_image_size(MKFS_FILESYSTEM_INVALID, 64ULL * kMiB) == MKFS_STATUS_INVALID_ARGUMENT,
          "whole-image validation rejects invalid kind");
}

void test_read_only_and_nonzero_fill()
{
    const std::uint64_t size = 64ULL * kMiB;
    const mkfs_filesystem_kind kinds[] = {
        MKFS_FILESYSTEM_FAT16,
        MKFS_FILESYSTEM_FAT32,
        MKFS_FILESYSTEM_EXFAT,
        MKFS_FILESYSTEM_NTFS
    };
    for (mkfs_filesystem_kind kind : kinds) {
        MemoryByteIO disk(size);
        disk.fill_logical(0xCCU);
        disk.read_only = true;
        mkfs_filesystem_request request = fs_request(kind);
        mkfs_filesystem_result result{};
        check(mkfs_filesystem_format(disk.descriptor(), &request, &result) == MKFS_STATUS_UNSUPPORTED,
              std::string("read-only backing maps to unsupported for ") + mkfs_filesystem_name(kind));
        check(disk.range_has_value(0U, size, 0xCCU),
              std::string("read-only rejection leaves bytes untouched for ") + mkfs_filesystem_name(kind));
        check(disk.count_ops(ByteIoOp::Write) + disk.count_ops(ByteIoOp::Fill) > 0U,
              std::string("read-only rejection records attempted writes for ") + mkfs_filesystem_name(kind));
        check(!disk.has_successful_write_outside(0U, size),
              std::string("read-only rejection has no successful writes for ") + mkfs_filesystem_name(kind));
        check(disk.guards_intact(), "read-only rejection keeps guards intact");
    }

    MemoryByteIO filled(size);
    filled.fill_logical(0xCCU);
    mkfs_filesystem_request request = fs_request(MKFS_FILESYSTEM_FAT16);
    mkfs_filesystem_result result{};
    check(mkfs_filesystem_format(filled.descriptor(), &request, &result) == MKFS_STATUS_OK,
          "formatter uses non-zero fill on FAT16");
    bool saw_extra_fill = false;
    for (const ByteIoOp& op : filled.ops) {
        if (op.kind == ByteIoOp::Fill && op.value == 0U) {
            saw_extra_fill = true;
        } else if (op.kind == ByteIoOp::Fill && op.value != 0U) {
            check(false, "formatter only fills formatted metadata ranges with zero");
        }
    }
    check(saw_extra_fill, "formatter attempts zero fill of metadata ranges");
    check(filled.guards_intact(), "filled formatting keeps provider guards intact");
}

} // namespace

int main()
{
    test_filesystem_boots_and_geometry();
    test_partition_view_sentinels();
    test_start_lba_and_field_widths();
    test_sector_size_alignment_and_rejections();
    test_read_only_and_nonzero_fill();
    return test_report();
}
