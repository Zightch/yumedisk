#include "tables.h"

#include "ntfs.h"
#include "util.h"

#include <string.h>

typedef struct ntfs_attrdef_spec {
    const char* name;
    uint32_t type;
    uint32_t collation_rule;
    uint64_t minimum_size;
    uint64_t maximum_size;
} ntfs_attrdef_spec;

static const ntfs_attrdef_spec NTFS_ATTRDEF_SPECS[] = {
    { "$STANDARD_INFORMATION", NTFS_ATTR_STANDARD_INFORMATION, NTFS_COLLATION_BINARY, 48U, 72U },
    { "$ATTRIBUTE_LIST", NTFS_ATTR_ATTRIBUTE_LIST, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$FILE_NAME", NTFS_ATTR_FILE_NAME, NTFS_COLLATION_FILE_NAME, 66U, 578U },
    { "$OBJECT_ID", NTFS_ATTR_OBJECT_ID, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$SECURITY_DESCRIPTOR", NTFS_ATTR_SECURITY_DESCRIPTOR, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$VOLUME_NAME", NTFS_ATTR_VOLUME_NAME, NTFS_COLLATION_BINARY, 0U, 256U },
    { "$VOLUME_INFORMATION", NTFS_ATTR_VOLUME_INFORMATION, NTFS_COLLATION_BINARY, 12U, 12U },
    { "$DATA", NTFS_ATTR_DATA, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$INDEX_ROOT", NTFS_ATTR_INDEX_ROOT, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$INDEX_ALLOCATION", NTFS_ATTR_INDEX_ALLOCATION, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$BITMAP", NTFS_ATTR_BITMAP, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$REPARSE_POINT", NTFS_ATTR_REPARSE_POINT, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$EA_INFORMATION", NTFS_ATTR_EA_INFORMATION, NTFS_COLLATION_BINARY, 8U, UINT64_MAX },
    { "$EA", NTFS_ATTR_EA, NTFS_COLLATION_BINARY, 0U, UINT64_MAX },
    { "$LOGGED_UTILITY_STREAM", NTFS_ATTR_LOGGED_UTILITY_STREAM, NTFS_COLLATION_BINARY, 0U, UINT64_MAX }
};

size_t ntfs_build_upcase_table(uint8_t* data, size_t data_capacity) {
    uint32_t codepoint;

    if ((data == NULL) || (data_capacity < NTFS_UPCASE_TABLE_BYTES)) {
        return 0U;
    }

    for (codepoint = 0U; codepoint <= 0xFFFFU; ++codepoint) {
        uint16_t mapped = (uint16_t)codepoint;

        if ((codepoint >= (uint32_t)'a') && (codepoint <= (uint32_t)'z')) {
            mapped = (uint16_t)(codepoint - ((uint32_t)'a' - (uint32_t)'A'));
        }
        mkfs_store_le16(data + ((size_t)codepoint * 2U), mapped);
    }
    return NTFS_UPCASE_TABLE_BYTES;
}

size_t ntfs_build_attrdef_table(uint8_t* data, size_t data_capacity) {
    size_t index;

    if ((data == NULL) || (data_capacity < NTFS_ATTRDEF_TABLE_BYTES)) {
        return 0U;
    }

    memset(data, 0, data_capacity);
    for (index = 0U; index < (sizeof(NTFS_ATTRDEF_SPECS) / sizeof(NTFS_ATTRDEF_SPECS[0])); ++index) {
        uint8_t* entry = data + (index * NTFS_ATTRDEF_ENTRY_BYTES);

        mkfs_ascii_to_utf16le(entry + 0U, 64U, NTFS_ATTRDEF_SPECS[index].name);
        mkfs_store_le32(entry + 128U, NTFS_ATTRDEF_SPECS[index].type);
        mkfs_store_le32(entry + 132U, 0U);
        mkfs_store_le32(entry + 136U, NTFS_ATTRDEF_SPECS[index].collation_rule);
        mkfs_store_le32(entry + 140U, 0U);
        mkfs_store_le64(entry + 144U, NTFS_ATTRDEF_SPECS[index].minimum_size);
        mkfs_store_le64(entry + 152U, NTFS_ATTRDEF_SPECS[index].maximum_size);
    }
    return NTFS_ATTRDEF_TABLE_BYTES;
}
