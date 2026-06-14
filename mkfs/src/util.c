#include "util.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

const char* mkfs_status_string(mkfs_status status) {
    switch (status) {
    case MKFS_STATUS_OK:
        return "ok";
    case MKFS_STATUS_USAGE:
        return "usage";
    case MKFS_STATUS_INVALID_ARGUMENT:
        return "invalid-argument";
    case MKFS_STATUS_NOT_FOUND:
        return "not-found";
    case MKFS_STATUS_ALREADY_EXISTS:
        return "already-exists";
    case MKFS_STATUS_IO_ERROR:
        return "io-error";
    case MKFS_STATUS_UNSUPPORTED:
        return "unsupported";
    case MKFS_STATUS_LAYOUT_ERROR:
        return "layout-error";
    case MKFS_STATUS_NO_MEMORY:
        return "no-memory";
    case MKFS_STATUS_NOT_IMPLEMENTED:
        return "not-implemented";
    default:
        return "unknown";
    }
}

const char* mkfs_fs_name(mkfs_fs_kind fs_kind) {
    switch (fs_kind) {
    case MKFS_FS_FAT16:
        return "fat16";
    case MKFS_FS_FAT32:
        return "fat32";
    case MKFS_FS_NTFS:
        return "ntfs";
    case MKFS_FS_EXFAT:
        return "exfat";
    default:
        return "invalid";
    }
}

const char* mkfs_partition_name(mkfs_partition_kind partition_kind) {
    switch (partition_kind) {
    case MKFS_PARTITION_GPT:
        return "gpt";
    case MKFS_PARTITION_MBR:
        return "mbr";
    default:
        return "invalid";
    }
}

uint64_t mkfs_align_up_u64(uint64_t value, uint64_t alignment) {
    if (alignment == 0U) {
        return value;
    }
    return ((value + alignment - 1U) / alignment) * alignment;
}

uint64_t mkfs_align_down_u64(uint64_t value, uint64_t alignment) {
    if (alignment == 0U) {
        return value;
    }
    return (value / alignment) * alignment;
}

int mkfs_is_power_of_two_u32(uint32_t value) {
    return (value != 0U) && ((value & (value - 1U)) == 0U);
}

void mkfs_store_le16(uint8_t* dst, uint16_t value) {
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8) & 0xFFU);
}

void mkfs_store_le32(uint8_t* dst, uint32_t value) {
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8) & 0xFFU);
    dst[2] = (uint8_t)((value >> 16) & 0xFFU);
    dst[3] = (uint8_t)((value >> 24) & 0xFFU);
}

void mkfs_store_le64(uint8_t* dst, uint64_t value) {
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8) & 0xFFU);
    dst[2] = (uint8_t)((value >> 16) & 0xFFU);
    dst[3] = (uint8_t)((value >> 24) & 0xFFU);
    dst[4] = (uint8_t)((value >> 32) & 0xFFU);
    dst[5] = (uint8_t)((value >> 40) & 0xFFU);
    dst[6] = (uint8_t)((value >> 48) & 0xFFU);
    dst[7] = (uint8_t)((value >> 56) & 0xFFU);
}

uint32_t mkfs_crc32(const void* data, size_t length) {
    static uint32_t table[256];
    static int initialized = 0;
    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFUL;
    size_t index;

    if (!initialized) {
        uint32_t i;
        for (i = 0U; i < 256U; ++i) {
            uint32_t value = i;
            uint32_t bit;
            for (bit = 0U; bit < 8U; ++bit) {
                value = (value & 1U) ? (0xEDB88320UL ^ (value >> 1U)) : (value >> 1U);
            }
            table[i] = value;
        }
        initialized = 1;
    }

    for (index = 0U; index < length; ++index) {
        crc = table[(crc ^ bytes[index]) & 0xFFU] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFUL;
}

void mkfs_fill_random_bytes(void* data, size_t length) {
    static uint64_t state = 0U;
    uint8_t* bytes = (uint8_t*)data;
    size_t index;

    if (state == 0U) {
        state = ((uint64_t)time(NULL) << 32U) ^ (uint64_t)(uintptr_t)&state ^ 0x9E3779B97F4A7C15ULL;
    }

    for (index = 0U; index < length; ++index) {
        state ^= state << 13U;
        state ^= state >> 7U;
        state ^= state << 17U;
        bytes[index] = (uint8_t)(state & 0xFFU);
    }
}

uint32_t mkfs_make_volume_serial(void) {
    uint32_t serial = 0U;
    mkfs_fill_random_bytes(&serial, sizeof(serial));
    return serial;
}

void mkfs_set_ascii_field(uint8_t* dst, size_t length, const char* text, char fill) {
    size_t index;
    size_t text_length = (text != NULL) ? strlen(text) : 0U;

    for (index = 0U; index < length; ++index) {
        dst[index] = (uint8_t)fill;
    }
    for (index = 0U; (index < length) && (index < text_length); ++index) {
        dst[index] = (uint8_t)text[index];
    }
}

void mkfs_ascii_to_utf16le(uint8_t* dst, size_t max_chars, const char* text) {
    size_t index;

    memset(dst, 0, max_chars * 2U);
    if (text == NULL) {
        return;
    }

    for (index = 0U; (index < max_chars) && (text[index] != '\0'); ++index) {
        mkfs_store_le16(dst + (index * 2U), (uint16_t)(uint8_t)text[index]);
    }
}
