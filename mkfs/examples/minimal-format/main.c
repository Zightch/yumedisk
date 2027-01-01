#include <byteio.h>
#include <mkfs/format.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Minimal caller-owned memory ByteIO. This example links only the mkfs
 * formatting components; it has no path, plugin loader, CLI or Media.
 */
typedef struct example_disk {
    uint8_t* bytes;
    uint64_t size_bytes;
    int read_only;
    uint64_t flush_count;
} example_disk;

static byteio_status BYTEIO_CALL example_read(
    byteio* io,
    uint64_t offset,
    void* data,
    uint64_t length)
{
    example_disk* disk = (example_disk*)io->context;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (data == NULL) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    memcpy(data, disk->bytes + offset, (size_t)length);
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL example_write(
    byteio* io,
    uint64_t offset,
    const void* data,
    uint64_t length)
{
    example_disk* disk = (example_disk*)io->context;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (data == NULL) {
        return BYTEIO_STATUS_INVALID_ARGUMENT;
    }
    if (disk->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    memcpy(disk->bytes + offset, data, (size_t)length);
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL example_fill(
    byteio* io,
    uint64_t offset,
    uint64_t length,
    uint8_t value)
{
    example_disk* disk = (example_disk*)io->context;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    if ((offset > io->size_bytes) || (length > (io->size_bytes - offset))) {
        return BYTEIO_STATUS_OUT_OF_RANGE;
    }
    if (length == 0U) {
        return BYTEIO_STATUS_OK;
    }
    if (disk->read_only != 0) {
        return BYTEIO_STATUS_READ_ONLY;
    }
    memset(disk->bytes + offset, (int)value, (size_t)length);
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL example_flush(byteio* io)
{
    example_disk* disk = (example_disk*)io->context;

    if (disk == NULL) {
        return BYTEIO_STATUS_INVALID_STATE;
    }
    disk->flush_count += 1U;
    return BYTEIO_STATUS_OK;
}

static int example_disk_init(example_disk* disk, byteio* io, uint64_t size_bytes)
{
    memset(disk, 0, sizeof(*disk));
    disk->bytes = (uint8_t*)calloc(1U, (size_t)size_bytes);
    if (disk->bytes == NULL) {
        return 0;
    }
    disk->size_bytes = size_bytes;
    memset(io, 0, sizeof(*io));
    io->abi_version = BYTEIO_ABI_VERSION;
    io->struct_size = (uint32_t)sizeof(*io);
    io->context = disk;
    io->size_bytes = size_bytes;
    io->read_at = example_read;
    io->write_at = example_write;
    io->fill_range = example_fill;
    io->flush = example_flush;
    return 1;
}

int main(void)
{
    const uint64_t disk_size_bytes = 16ULL * 1024ULL * 1024ULL;
    example_disk disk;
    byteio io;
    mkfs_format_request request;
    mkfs_format_outcome outcome;
    mkfs_status status;

    if (!example_disk_init(&disk, &io, disk_size_bytes)) {
        fprintf(stderr, "allocation failed\n");
        return 1;
    }

    memset(&request, 0, sizeof(request));
    request.filesystem = MKFS_FILESYSTEM_FAT16;
    request.partition_kind = MKFS_PARTITION_GPT;
    request.sector_size = 512U;
    request.align_sectors = 8U;

    status = mkfs_format_disk(&io, &request, &outcome);
    if (status != MKFS_STATUS_OK) {
        fprintf(
            stderr,
            "format failed at step %d: %s\n",
            (int)outcome.failed_step,
            mkfs_status_string(status));
        free(disk.bytes);
        return 1;
    }

    printf(
        "formatted fs=%s partition=%s start_lba=%llu sectors=%llu flush_count=%llu\n",
        mkfs_filesystem_name(request.filesystem),
        mkfs_partition_kind_name(request.partition_kind),
        (unsigned long long)outcome.layout.partition_first_lba,
        (unsigned long long)outcome.layout.partition_sector_count,
        (unsigned long long)disk.flush_count);

    /* The caller keeps ownership of the disk ByteIO and releases it last. */
    free(disk.bytes);
    return 0;
}
