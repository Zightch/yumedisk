#include "component.h"
#include <mkfs/format.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define CHECK(cond, name)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL %s (%s:%d)\n", name, __FILE__, __LINE__);     \
            return 0;                                                           \
        }                                                                       \
    } while (0)

typedef struct format_case {
    mkfs_filesystem_kind filesystem;
    mkfs_partition_kind table;
    uint8_t mbr_type;
    const char* name;
} format_case;

static uint16_t load_le16(const uint8_t* bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8U));
}

static uint32_t load_le32(const uint8_t* bytes)
{
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8U) |
           ((uint32_t)bytes[2] << 16U) |
           ((uint32_t)bytes[3] << 24U);
}

static uint64_t load_le64(const uint8_t* bytes)
{
    return (uint64_t)load_le32(bytes) |
           ((uint64_t)load_le32(bytes + 4U) << 32U);
}

static uint32_t independent_crc32(const void* data, size_t length)
{
    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFU;
    size_t index;

    for (index = 0U; index < length; ++index) {
        unsigned bit;
        crc ^= bytes[index];
        for (bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) ? (0xEDB88320U ^ (crc >> 1U)) : (crc >> 1U);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

static int read_exact(byteio* io, uint64_t offset, void* data, size_t length)
{
    return byteio_read_at(io, offset, data, length) == BYTEIO_STATUS_OK;
}

static int range_is_byte(byteio* io, uint64_t offset, uint64_t length, uint8_t value)
{
    uint8_t buffer[4096];
    uint64_t position = 0U;

    while (position < length) {
        uint64_t chunk = length - position;
        size_t i;
        if (chunk > sizeof(buffer)) {
            chunk = sizeof(buffer);
        }
        if (!read_exact(io, offset + position, buffer, (size_t)chunk)) {
            return 0;
        }
        for (i = 0U; i < (size_t)chunk; ++i) {
            if (buffer[i] != value) {
                return 0;
            }
        }
        position += chunk;
    }
    return 1;
}

static int verify_table_and_boot(
    byteio* io,
    const format_case* item,
    const mkfs_format_outcome* outcome)
{
    uint8_t sector[512];
    uint8_t boot[512];
    uint8_t backup[512];
    uint8_t entries[128U * 128U];
    uint64_t partition_offset = outcome->layout.partition_offset_bytes;
    uint64_t partition_size = outcome->layout.partition_size_bytes;

    CHECK(read_exact(io, 0U, sector, sizeof(sector)), "read sector zero");
    if (item->table == MKFS_PARTITION_MBR) {
        CHECK(sector[510] == 0x55U && sector[511] == 0xAAU, "MBR signature");
        CHECK(sector[450] == item->mbr_type, "MBR partition type");
        CHECK(load_le32(sector + 454U) == outcome->layout.partition_first_lba, "MBR start LBA");
        CHECK(load_le32(sector + 458U) == outcome->layout.partition_sector_count, "MBR sector count");
    } else {
        uint8_t header_copy[92];
        CHECK(sector[510] == 0x55U && sector[511] == 0xAAU, "protective MBR signature");
        CHECK(sector[450] == 0xEEU, "protective MBR type");
        CHECK(read_exact(io, outcome->layout.gpt_primary_header_lba * 512U, sector, sizeof(sector)),
              "read primary GPT header");
        CHECK(memcmp(sector, "EFI PART", 8U) == 0, "primary GPT signature");
        CHECK(load_le32(sector + 80U) == 128U && load_le32(sector + 84U) == 128U, "GPT entry geometry");
        CHECK(load_le64(sector + 24U) == outcome->layout.gpt_primary_header_lba, "GPT primary current LBA");
        CHECK(load_le64(sector + 32U) == outcome->layout.gpt_backup_header_lba, "GPT primary backup LBA");
        memcpy(header_copy, sector, sizeof(header_copy));
        memset(header_copy + 16U, 0, 4U);
        CHECK(load_le32(sector + 16U) == independent_crc32(header_copy, sizeof(header_copy)),
              "primary GPT header CRC");
        CHECK(read_exact(io,
                         outcome->layout.gpt_primary_entries_lba * 512U,
                         entries,
                         sizeof(entries)),
              "read primary GPT entries");
        CHECK(load_le32(sector + 88U) == independent_crc32(entries, sizeof(entries)),
              "primary GPT entries CRC");
        CHECK(load_le64(sector + 40U) == outcome->layout.first_usable_lba &&
                  load_le64(sector + 48U) == outcome->layout.last_usable_lba,
              "GPT usable range");
        CHECK(load_le64(entries + 32U) == outcome->layout.partition_first_lba &&
                  load_le64(entries + 40U) == outcome->layout.partition_last_lba,
              "GPT partition entry bounds");
        CHECK(read_exact(io, outcome->layout.gpt_backup_header_lba * 512U, backup, sizeof(backup)),
              "read backup GPT header");
        CHECK(memcmp(backup, "EFI PART", 8U) == 0, "backup GPT signature");
        CHECK(load_le64(backup + 24U) == outcome->layout.gpt_backup_header_lba &&
                  load_le64(backup + 32U) == outcome->layout.gpt_primary_header_lba,
              "backup GPT current and alternate LBA");
        memcpy(header_copy, backup, sizeof(header_copy));
        memset(header_copy + 16U, 0, 4U);
        CHECK(load_le32(backup + 16U) == independent_crc32(header_copy, sizeof(header_copy)),
              "backup GPT header CRC");

        const uint64_t before_start =
            (outcome->layout.gpt_primary_entries_lba + outcome->layout.gpt_entry_sectors) * 512U;
        CHECK(range_is_byte(io, before_start, partition_offset - before_start, 0xCCU),
              "GPT gap before partition untouched");
        const uint64_t after_start = (outcome->layout.partition_last_lba + 1U) * 512U;
        const uint64_t after_end = outcome->layout.gpt_backup_entries_lba * 512U;
        CHECK(range_is_byte(io, after_start, after_end - after_start, 0xCCU),
              "GPT gap after partition untouched");
    }
    if (item->table == MKFS_PARTITION_MBR) {
        CHECK(range_is_byte(io, 512U, partition_offset - 512U, 0xCCU),
              "MBR gap before partition untouched");
    }

    CHECK(read_exact(io, partition_offset, boot, sizeof(boot)), "read filesystem boot sector");
    if ((item->filesystem == MKFS_FILESYSTEM_FAT16) ||
        (item->filesystem == MKFS_FILESYSTEM_FAT32)) {
        uint64_t total = load_le16(boot + 19U);
        if (total == 0U) {
            total = load_le32(boot + 32U);
        }
        CHECK(load_le16(boot + 11U) == 512U, "FAT boot logical sector size");
        CHECK(load_le32(boot + 28U) == (uint32_t)outcome->layout.partition_first_lba,
              "FAT hidden sectors match partition start LBA");
        CHECK(memcmp(boot + 3U, "MSDOS5.0", 8U) == 0, "FAT OEM name");
        CHECK(boot[510] == 0x55U && boot[511] == 0xAAU, "FAT boot signature");
        CHECK(total == partition_size / 512U, "FAT total sectors match partition ByteIO");
        if (item->filesystem == MKFS_FILESYSTEM_FAT16) {
            CHECK(memcmp(boot + 54U, "FAT16   ", 8U) == 0, "FAT16 type string");
        } else {
            CHECK(memcmp(boot + 82U, "FAT32   ", 8U) == 0, "FAT32 type string");
        }
    } else if (item->filesystem == MKFS_FILESYSTEM_EXFAT) {
        CHECK(memcmp(boot + 3U, "EXFAT   ", 8U) == 0, "exFAT signature");
        CHECK(boot[510] == 0x55U && boot[511] == 0xAAU, "exFAT boot signature");
        CHECK(load_le64(boot + 64U) == outcome->layout.partition_first_lba,
              "exFAT partition offset matches start LBA");
        CHECK(load_le64(boot + 72U) == partition_size / 512U,
              "exFAT volume length matches partition ByteIO");
        CHECK(boot[108] == 9U, "exFAT bytes-per-sector shift");
    } else {
        uint64_t mft_lcn;
        uint64_t cluster_size;
        uint8_t signature[4];
        CHECK(load_le16(boot + 11U) == 512U, "NTFS boot logical sector size");
        CHECK(load_le32(boot + 28U) == (uint32_t)outcome->layout.partition_first_lba,
              "NTFS hidden sectors match partition start LBA");
        CHECK(memcmp(boot + 3U, "NTFS    ", 8U) == 0, "NTFS signature");
        CHECK(boot[510] == 0x55U && boot[511] == 0xAAU, "NTFS boot signature");
        CHECK(load_le64(boot + 40U) == (partition_size / 512U) - 1U,
              "NTFS total sectors match partition ByteIO");
        mft_lcn = load_le64(boot + 48U);
        cluster_size = (uint64_t)boot[13] * 512U;
        CHECK(read_exact(io, partition_offset + (mft_lcn * cluster_size), signature, sizeof(signature)),
              "read NTFS MFT record");
        CHECK(memcmp(signature, "FILE", 4U) == 0, "NTFS MFT signature");
    }
    return 1;
}

static int run_format_cases(byteio_test_create_fn create, byteio_test_destroy_fn destroy)
{
    static const format_case cases[] = {
        { MKFS_FILESYSTEM_FAT16, MKFS_PARTITION_GPT, 0x0EU, "fat16/gpt" },
        { MKFS_FILESYSTEM_FAT32, MKFS_PARTITION_MBR, 0x0CU, "fat32/mbr" },
        { MKFS_FILESYSTEM_EXFAT, MKFS_PARTITION_GPT, 0x07U, "exfat/gpt" },
        { MKFS_FILESYSTEM_NTFS, MKFS_PARTITION_MBR, 0x07U, "ntfs/mbr" }
    };
    const uint64_t disk_size = 64ULL * 1024ULL * 1024ULL;
    byteio* io = create(disk_size, 0U);
    size_t index;

    CHECK(io != NULL && byteio_is_valid(io) && io->size_bytes == disk_size, "create provider disk");

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        const format_case* item = &cases[index];
        mkfs_format_request request;
        mkfs_format_outcome outcome;
        mkfs_status status;
        uint8_t probe = 0U;
        uint64_t probe_offset;

        CHECK(byteio_fill_range(io, 0U, disk_size, 0xCCU) == BYTEIO_STATUS_OK,
              "fill provider disk sentinel");
        memset(&request, 0, sizeof(request));
        request.filesystem = item->filesystem;
        request.partition_kind = item->table;
        request.sector_size = 512U;
        request.align_sectors = 8U;
        memset(&outcome, 0, sizeof(outcome));
        status = mkfs_format_disk(io, &request, &outcome);
        if (status != MKFS_STATUS_OK) {
            fprintf(stderr, "FAIL format %s status=%s step=%d\n",
                    item->name,
                    mkfs_status_string(status),
                    (int)outcome.failed_step);
            destroy(io);
            return 0;
        }
        CHECK(outcome.failed_step == MKFS_FORMAT_STEP_NONE, "format outcome has no failed step");
        CHECK(outcome.filesystem.mbr_partition_type == item->mbr_type, "formatter MBR type");
        CHECK(outcome.layout.disk_size_bytes == disk_size, "layout disk size");
        CHECK(verify_table_and_boot(io, item, &outcome), "verify table and filesystem boot");

        CHECK(byteio_is_valid(io) && io->size_bytes == disk_size,
              "borrowed provider ByteIO remains valid after format");
        probe_offset = outcome.layout.partition_offset_bytes +
                       outcome.layout.partition_size_bytes - 1U;
        probe = 0x5AU;
        CHECK(byteio_write_at(io, probe_offset, &probe, 1U) == BYTEIO_STATUS_OK,
              "borrowed provider remains writable after format");
        probe = 0U;
        CHECK(byteio_read_at(io, probe_offset, &probe, 1U) == BYTEIO_STATUS_OK && probe == 0x5AU,
              "borrowed provider readback after format");
        CHECK(byteio_flush(io) == BYTEIO_STATUS_OK, "borrowed provider flush after format");
        printf("PASS format %s\n", item->name);
        fflush(stdout);
    }

    destroy(io);

    {
        const uint64_t failure_size = 16ULL * 1024ULL * 1024ULL;
        byteio* read_only = create(failure_size, BYTEIO_TEST_FLAG_READ_ONLY);
        mkfs_format_request request;
        mkfs_format_outcome outcome;
        uint8_t sector[512];
        size_t i;

        CHECK(read_only != NULL, "create read-only provider");
        memset(&request, 0, sizeof(request));
        request.filesystem = MKFS_FILESYSTEM_FAT16;
        request.partition_kind = MKFS_PARTITION_GPT;
        request.sector_size = 512U;
        request.align_sectors = 8U;
        memset(&outcome, 0, sizeof(outcome));
        CHECK(mkfs_format_disk(read_only, &request, &outcome) == MKFS_STATUS_UNSUPPORTED,
              "read-only provider rejects format");
        CHECK(outcome.failed_step == MKFS_FORMAT_STEP_FORMAT_PARTITION,
              "read-only provider fails at format step");
        memset(sector, 0xAA, sizeof(sector));
        CHECK(read_exact(read_only, 0U, sector, sizeof(sector)), "read read-only provider sector");
        for (i = 0U; i < sizeof(sector); ++i) {
            CHECK(sector[i] == 0U, "read-only provider keeps zero table sector");
        }
        destroy(read_only);
        printf("PASS format read-only provider\n");
        fflush(stdout);
    }

    {
        const uint64_t failure_size = 16ULL * 1024ULL * 1024ULL;
        byteio* fail_flush = create(failure_size, BYTEIO_TEST_FLAG_FAIL_FLUSH);
        mkfs_format_request request;
        mkfs_format_outcome outcome;
        uint8_t sector[512];

        CHECK(fail_flush != NULL, "create flush-failing provider");
        memset(&request, 0, sizeof(request));
        request.filesystem = MKFS_FILESYSTEM_FAT16;
        request.partition_kind = MKFS_PARTITION_GPT;
        request.sector_size = 512U;
        request.align_sectors = 8U;
        memset(&outcome, 0, sizeof(outcome));
        CHECK(mkfs_format_disk(fail_flush, &request, &outcome) == MKFS_STATUS_IO_ERROR,
              "flush-failing provider reports IO error");
        CHECK(outcome.failed_step == MKFS_FORMAT_STEP_FLUSH_DISK,
              "flush-failing provider fails at flush step");
        CHECK(read_exact(fail_flush, 0U, sector, sizeof(sector)), "read flush-failing provider sector");
        CHECK(sector[510] == 0x55U && sector[511] == 0xAAU, "flush failure keeps written table observable");
        destroy(fail_flush);
        printf("PASS format flush-failure provider\n");
        fflush(stdout);
    }

    CHECK(1, "format provider matrix");
    return 1;
}

int main(int argc, char** argv)
{
    void* handle;
    byteio_test_create_fn create;
    byteio_test_destroy_fn destroy;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <provider-library>\n", argv[0]);
        return 2;
    }
#ifdef _WIN32
    {
        union {
            FARPROC proc;
            byteio_test_create_fn fn;
        } create_symbol;
        union {
            FARPROC proc;
            byteio_test_destroy_fn fn;
        } destroy_symbol;

        handle = (void*)LoadLibraryA(argv[1]);
        if (handle == NULL) {
            fprintf(stderr, "load failed: %s error=%lu\n", argv[1], (unsigned long)GetLastError());
            return 2;
        }
        create_symbol.proc = GetProcAddress((HMODULE)handle, "byteio_test_provider_create");
        destroy_symbol.proc = GetProcAddress((HMODULE)handle, "byteio_test_provider_destroy");
        create = create_symbol.fn;
        destroy = destroy_symbol.fn;
    }
#else
    {
        union {
            void* ptr;
            byteio_test_create_fn fn;
        } create_symbol;
        union {
            void* ptr;
            byteio_test_destroy_fn fn;
        } destroy_symbol;

        handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (handle == NULL) {
            fprintf(stderr, "load failed: %s: %s\n", argv[1], dlerror());
            return 2;
        }
        create_symbol.ptr = dlsym(handle, "byteio_test_provider_create");
        destroy_symbol.ptr = dlsym(handle, "byteio_test_provider_destroy");
        create = create_symbol.fn;
        destroy = destroy_symbol.fn;
    }
#endif
    if (create == NULL || destroy == NULL) {
        fprintf(stderr, "missing provider entry in %s\n", argv[1]);
#ifdef _WIN32
        FreeLibrary((HMODULE)handle);
#else
        dlclose(handle);
#endif
        return 2;
    }
    {
        int ok = run_format_cases(create, destroy);
#ifdef _WIN32
        FreeLibrary((HMODULE)handle);
#else
        dlclose(handle);
#endif
        if (!ok) {
            return 1;
        }
    }
    printf("RESULT PASS format-provider %s\n", argv[1]);
    return 0;
}
