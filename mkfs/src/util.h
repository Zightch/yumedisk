#ifndef YUMEDISK_MKFS_UTIL_H
#define YUMEDISK_MKFS_UTIL_H

#include "common.h"

#include <stddef.h>
#include <stdint.h>

#define MKFS_ARRAY_COUNT(values) (sizeof(values) / sizeof((values)[0]))

typedef struct mkfs_guid {
    uint8_t bytes[16];
} mkfs_guid;

uint64_t mkfs_align_up_u64(uint64_t value, uint64_t alignment);
uint64_t mkfs_align_down_u64(uint64_t value, uint64_t alignment);
int mkfs_is_power_of_two_u32(uint32_t value);
int mkfs_compute_new_size_bytes(uint64_t new_size_mib, uint64_t* size_bytes);

void mkfs_store_le16(uint8_t* dst, uint16_t value);
void mkfs_store_le32(uint8_t* dst, uint32_t value);
void mkfs_store_le64(uint8_t* dst, uint64_t value);
uint32_t mkfs_crc32(const void* data, size_t length);
void mkfs_fill_random_bytes(void* data, size_t length);
uint32_t mkfs_make_volume_serial(void);
void mkfs_set_ascii_field(uint8_t* dst, size_t length, const char* text, char fill);
void mkfs_ascii_to_utf16le(uint8_t* dst, size_t max_chars, const char* text);

const char* mkfs_fs_name(mkfs_fs_kind fs_kind);
const char* mkfs_partition_name(mkfs_partition_kind partition_kind);

#endif
