#include "internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
    #include <windows.h>
    #include <bcrypt.h>
#else
    #include <stdatomic.h>
    #include <unistd.h>
    #if defined(__linux__)
        #include <sys/random.h>
    #endif
#endif

static void vmdk_write_le32_bytes(unsigned char* data, uint32_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
}

static void vmdk_write_le64_bytes(unsigned char* data, uint64_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
    data[4] = (unsigned char)((value >> 32U) & 0xffU);
    data[5] = (unsigned char)((value >> 40U) & 0xffU);
    data[6] = (unsigned char)((value >> 48U) & 0xffU);
    data[7] = (unsigned char)((value >> 56U) & 0xffU);
}

static char vmdk_ascii_lower(char value)
{
    if ((value >= 'A') && (value <= 'Z')) {
        return (char)(value + ('a' - 'A'));
    }
    return value;
}

static int vmdk_is_ascii_space(char value)
{
    return (value == ' ') || (value == '\t');
}

static size_t vmdk_trim_left(const char* text, size_t length)
{
    size_t start = 0U;

    while ((start < length) && vmdk_is_ascii_space(text[start])) {
        start += 1U;
    }
    return start;
}

static size_t vmdk_trim_right(const char* text, size_t length)
{
    while ((length > 0U) && vmdk_is_ascii_space(text[length - 1U])) {
        length -= 1U;
    }
    return length;
}

static int vmdk_parse_u64_decimal(
    const char* text,
    size_t length,
    uint64_t* value_out)
{
    uint64_t value = 0U;
    size_t index;

    if ((text == NULL) || (value_out == NULL) || (length == 0U)) {
        return 0;
    }
    for (index = 0U; index < length; ++index) {
        unsigned char digit;

        if ((text[index] < '0') || (text[index] > '9')) {
            return 0;
        }
        digit = (unsigned char)(text[index] - '0');
        if (value > ((UINT64_MAX - (uint64_t)digit) / UINT64_C(10))) {
            return 0;
        }
        value = (value * UINT64_C(10)) + (uint64_t)digit;
    }
    *value_out = value;
    return 1;
}

static int vmdk_parse_u32_decimal(
    const char* text,
    size_t length,
    uint32_t* value_out)
{
    uint64_t value = 0U;

    if (!vmdk_parse_u64_decimal(text, length, &value) || (value > UINT32_MAX)) {
        return 0;
    }
    *value_out = (uint32_t)value;
    return 1;
}

static int vmdk_hex_digit(char value)
{
    if ((value >= '0') && (value <= '9')) {
        return (int)(value - '0');
    }
    if ((value >= 'a') && (value <= 'f')) {
        return (int)(value - 'a') + 10;
    }
    if ((value >= 'A') && (value <= 'F')) {
        return (int)(value - 'A') + 10;
    }
    return -1;
}

static int vmdk_parse_hex32(const char* text, size_t length, uint32_t* value_out)
{
    uint32_t value = 0U;
    size_t index;

    if ((text == NULL) || (value_out == NULL) || (length != 8U)) {
        return 0;
    }
    for (index = 0U; index < length; ++index) {
        int digit = vmdk_hex_digit(text[index]);

        if (digit < 0) {
            return 0;
        }
        value = (value << 4U) | (uint32_t)digit;
    }
    *value_out = value;
    return 1;
}

static int vmdk_parse_uuid_bytes(const char* text, size_t length, unsigned char uuid[16])
{
    unsigned char digits[32];
    size_t digit_count = 0U;
    size_t index;

    if (length == 36U) {
        const size_t hyphen_positions[4] = { 8U, 13U, 18U, 23U };
        size_t hyphen_index = 0U;

        for (index = 0U; index < length; ++index) {
            if ((hyphen_index < 4U) && (index == hyphen_positions[hyphen_index])) {
                if (text[index] != '-') {
                    return 0;
                }
                hyphen_index += 1U;
                continue;
            }
            digits[digit_count] = (unsigned char)text[index];
            digit_count += 1U;
        }
        if (hyphen_index != 4U) {
            return 0;
        }
    } else if (length == 32U) {
        for (index = 0U; index < length; ++index) {
            digits[index] = (unsigned char)text[index];
        }
        digit_count = 32U;
    } else {
        return 0;
    }

    for (index = 0U; index < 16U; ++index) {
        int high = vmdk_hex_digit((char)digits[index * 2U]);
        int low = vmdk_hex_digit((char)digits[(index * 2U) + 1U]);

        if ((high < 0) || (low < 0)) {
            return 0;
        }
        uuid[index] = (unsigned char)((high << 4) | low);
    }
    return 1;
}

int vmdk_uuid_is_zero(const unsigned char uuid[16])
{
    size_t index;

    for (index = 0U; index < 16U; ++index) {
        if (uuid[index] != 0U) {
            return 0;
        }
    }
    return 1;
}

void vmdk_format_uuid(const unsigned char uuid[16], char out[37])
{
    (void)snprintf(
        out,
        37U,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        (unsigned)uuid[0],
        (unsigned)uuid[1],
        (unsigned)uuid[2],
        (unsigned)uuid[3],
        (unsigned)uuid[4],
        (unsigned)uuid[5],
        (unsigned)uuid[6],
        (unsigned)uuid[7],
        (unsigned)uuid[8],
        (unsigned)uuid[9],
        (unsigned)uuid[10],
        (unsigned)uuid[11],
        (unsigned)uuid[12],
        (unsigned)uuid[13],
        (unsigned)uuid[14],
        (unsigned)uuid[15]);
}

static int vmdk_random_bytes(unsigned char* bytes, size_t length)
{
#if defined(_WIN32)
    return BCryptGenRandom(
               NULL,
               bytes,
               (ULONG)length,
               BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__linux__)
    return getrandom(bytes, length, 0) == (ssize_t)length;
#else
    {
        FILE* source = fopen("/dev/urandom", "rb");
        size_t count;

        if (source == NULL) {
            return 0;
        }
        count = fread(bytes, 1U, length, source);
        (void)fclose(source);
        return count == length;
    }
#endif
}

static uint64_t vmdk_fallback_serial(void)
{
#if defined(_WIN32)
    static volatile LONG64 counter = 0;
    return (uint64_t)InterlockedIncrement64(&counter);
#else
    static atomic_uint_fast64_t counter;
    return atomic_fetch_add_explicit(&counter, 1U, memory_order_relaxed) + 1U;
#endif
}

uint32_t vmdk_generate_cid(void)
{
    unsigned char raw[4];
    uint32_t value;

    if (!vmdk_random_bytes(raw, sizeof(raw))) {
        uint64_t serial = vmdk_fallback_serial();
        vmdk_write_le32_bytes(raw, (uint32_t)serial);
    }
    value = vmdk_read_le32(raw);
    if (value == VMDK_CID_NO_PARENT) {
        value = VMDK_CID_NO_PARENT - 1U;
    }
    return value;
}

void vmdk_generate_uuid(unsigned char uuid[16])
{
    if (!vmdk_random_bytes(uuid, 16U)) {
#if defined(_WIN32)
        uint64_t serial = vmdk_fallback_serial();
        uint32_t pid = GetCurrentProcessId();
#else
        uint64_t serial = vmdk_fallback_serial();
        uint32_t pid = (uint32_t)getpid();
#endif
        vmdk_write_le64_bytes(uuid, serial);
        vmdk_write_le32_bytes(uuid + 8U, (uint32_t)time(NULL));
        vmdk_write_le32_bytes(uuid + 12U, pid);
    }
    uuid[6] = (unsigned char)((uuid[6] & 0x0fU) | 0x40U);
    uuid[8] = (unsigned char)((uuid[8] & 0x3fU) | 0x80U);
}

void vmdk_descriptor_init(vmdk_descriptor* descriptor)
{
    if (descriptor != NULL) {
        memset(descriptor, 0, sizeof(*descriptor));
    }
}

static img_status vmdk_parse_ddb_value(
    vmdk_ddb* ddb,
    const char* key,
    const char* value,
    size_t value_length)
{
    if (strcmp(key, "ddb.adaptertype") == 0) {
        if ((value_length == 0U) || (value_length >= sizeof(ddb->adapter_type))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        memcpy(ddb->adapter_type, value, value_length);
        ddb->adapter_type[value_length] = '\0';
        ddb->has_adapter_type = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.geometry.cylinders") == 0) {
        if (!vmdk_parse_u64_decimal(value, value_length, &ddb->cylinders) ||
            (ddb->cylinders == 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_cylinders = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.geometry.heads") == 0) {
        if (!vmdk_parse_u64_decimal(value, value_length, &ddb->heads) ||
            (ddb->heads == 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_heads = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.geometry.sectors") == 0) {
        if (!vmdk_parse_u64_decimal(value, value_length, &ddb->sectors) ||
            (ddb->sectors == 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_sectors = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.virtualhwversion") == 0) {
        if (!vmdk_parse_u32_decimal(value, value_length, &ddb->virtual_hw_version) ||
            (ddb->virtual_hw_version == 0U)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_virtual_hw_version = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.toolsversion") == 0) {
        if (!vmdk_parse_u64_decimal(value, value_length, &ddb->tools_version)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_tools_version = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.uuid.image") == 0) {
        if (!vmdk_parse_uuid_bytes(value, value_length, ddb->uuid_image)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_uuid_image = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.uuid.parent") == 0) {
        if (!vmdk_parse_uuid_bytes(value, value_length, ddb->uuid_parent)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_uuid_parent = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.uuid.modification") == 0) {
        if (!vmdk_parse_uuid_bytes(value, value_length, ddb->uuid_modification)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_uuid_modification = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "ddb.uuid.parentmodification") == 0) {
        if (!vmdk_parse_uuid_bytes(value, value_length, ddb->uuid_parentmodification)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        ddb->has_uuid_parentmodification = 1;
        return IMG_STATUS_OK;
    }
    /* Unknown DDB keys are metadata and are ignored. */
    return IMG_STATUS_OK;
}

static int vmdk_value_has_control(const char* value, size_t length)
{
    size_t index;

    for (index = 0U; index < length; ++index) {
        unsigned char byte = (unsigned char)value[index];

        if ((byte < 0x20U) || (byte == 0x7fU)) {
            return 1;
        }
    }
    return 0;
}

static img_status vmdk_parse_extent_line(
    const char* line,
    size_t length,
    vmdk_descriptor* descriptor)
{
    size_t pos = 0U;
    size_t token_start;
    size_t token_length;
    vmdk_extent_desc* extent;

    if (descriptor->extent_count >= VMDK_MAX_EXTENTS) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    extent = &descriptor->extents[descriptor->extent_count];
    memset(extent, 0, sizeof(*extent));

    pos = vmdk_trim_left(line, length);
    token_start = pos;
    while ((pos < length) && !vmdk_is_ascii_space(line[pos])) {
        pos += 1U;
    }
    token_length = pos - token_start;
    if ((token_length == 2U) &&
        (vmdk_ascii_lower(line[token_start]) == 'r') &&
        (vmdk_ascii_lower(line[token_start + 1U]) == 'w')) {
        extent->access = VMDK_ACCESS_RW;
    } else if ((token_length == 6U) &&
               (vmdk_ascii_lower(line[token_start]) == 'r') &&
               (vmdk_ascii_lower(line[token_start + 1U]) == 'd') &&
               (vmdk_ascii_lower(line[token_start + 2U]) == 'o') &&
               (vmdk_ascii_lower(line[token_start + 3U]) == 'n') &&
               (vmdk_ascii_lower(line[token_start + 4U]) == 'l') &&
               (vmdk_ascii_lower(line[token_start + 5U]) == 'y')) {
        extent->access = VMDK_ACCESS_RDONLY;
    } else if ((token_length == 8U) &&
               (vmdk_ascii_lower(line[token_start]) == 'n') &&
               (vmdk_ascii_lower(line[token_start + 1U]) == 'o') &&
               (vmdk_ascii_lower(line[token_start + 2U]) == 'a') &&
               (vmdk_ascii_lower(line[token_start + 3U]) == 'c') &&
               (vmdk_ascii_lower(line[token_start + 4U]) == 'c') &&
               (vmdk_ascii_lower(line[token_start + 5U]) == 'e') &&
               (vmdk_ascii_lower(line[token_start + 6U]) == 's') &&
               (vmdk_ascii_lower(line[token_start + 7U]) == 's')) {
        extent->access = VMDK_ACCESS_NOACCESS;
    } else {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    pos = vmdk_trim_left(line + pos, length - pos) + pos;
    token_start = pos;
    while ((pos < length) && !vmdk_is_ascii_space(line[pos])) {
        pos += 1U;
    }
    token_length = pos - token_start;
    if (!vmdk_parse_u64_decimal(line + token_start, token_length, &extent->size_sectors) ||
        (extent->size_sectors == 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    pos = vmdk_trim_left(line + pos, length - pos) + pos;
    token_start = pos;
    while ((pos < length) && !vmdk_is_ascii_space(line[pos])) {
        pos += 1U;
    }
    token_length = pos - token_start;
    if ((token_length == 0U) || (token_length >= sizeof(extent->type))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    {
        size_t index;

        for (index = 0U; index < token_length; ++index) {
            char lowered = vmdk_ascii_lower(line[token_start + index]);

            if (vmdk_value_has_control(&lowered, 1U)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            extent->type[index] = lowered;
        }
        extent->type[token_length] = '\0';
    }

    pos = vmdk_trim_left(line + pos, length - pos) + pos;
    if ((pos >= length) || (line[pos] != '"')) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    pos += 1U;
    token_start = pos;
    while ((pos < length) && (line[pos] != '"')) {
        pos += 1U;
    }
    if (pos >= length) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    token_length = pos - token_start;
    if ((token_length == 0U) || (token_length >= sizeof(extent->filename))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vmdk_value_has_control(line + token_start, token_length)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    memcpy(extent->filename, line + token_start, token_length);
    extent->filename[token_length] = '\0';
    pos += 1U;

    pos = vmdk_trim_left(line + pos, length - pos) + pos;
    if (pos < length) {
        token_start = pos;
        while ((pos < length) && !vmdk_is_ascii_space(line[pos])) {
            pos += 1U;
        }
        token_length = pos - token_start;
        if (!vmdk_parse_u64_decimal(
                line + token_start,
                token_length,
                &extent->offset_sectors)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        extent->has_offset = 1;
        pos = vmdk_trim_left(line + pos, length - pos) + pos;
        if (pos < length) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }

    descriptor->extent_count += 1U;
    return IMG_STATUS_OK;
}

static img_status vmdk_parse_descriptor_line(
    const char* line,
    size_t length,
    vmdk_descriptor* descriptor,
    unsigned* seen_mask,
    int* seen_encoding,
    int* seen_parent_hint,
    int* seen_change_track)
{
    size_t start = vmdk_trim_left(line, length);
    size_t end = vmdk_trim_right(line, length);
    size_t token_start;
    size_t token_length;
    size_t equal_pos;
    size_t value_start;
    size_t value_end;
    char key[128];
    char value[VMDK_EXTENT_FILENAME_MAX];
    size_t value_length = 0U;
    size_t index;
    img_status status;

    if ((start >= end) || (line[start] == '#')) {
        return IMG_STATUS_OK;
    }

    token_start = start;
    while ((token_start < end) && !vmdk_is_ascii_space(line[token_start])) {
        token_start += 1U;
    }
    token_length = token_start - start;
    if (((token_length == 2U) &&
         (vmdk_ascii_lower(line[start]) == 'r') &&
         (vmdk_ascii_lower(line[start + 1U]) == 'w')) ||
        ((token_length == 6U) &&
         (vmdk_ascii_lower(line[start]) == 'r') &&
         (vmdk_ascii_lower(line[start + 1U]) == 'd') &&
         (vmdk_ascii_lower(line[start + 2U]) == 'o') &&
         (vmdk_ascii_lower(line[start + 3U]) == 'n') &&
         (vmdk_ascii_lower(line[start + 4U]) == 'l') &&
         (vmdk_ascii_lower(line[start + 5U]) == 'y')) ||
        ((token_length == 8U) &&
         (vmdk_ascii_lower(line[start]) == 'n') &&
         (vmdk_ascii_lower(line[start + 1U]) == 'o') &&
         (vmdk_ascii_lower(line[start + 2U]) == 'a') &&
         (vmdk_ascii_lower(line[start + 3U]) == 'c') &&
         (vmdk_ascii_lower(line[start + 4U]) == 'c') &&
         (vmdk_ascii_lower(line[start + 5U]) == 'e') &&
         (vmdk_ascii_lower(line[start + 6U]) == 's') &&
         (vmdk_ascii_lower(line[start + 7U]) == 's'))) {
        return vmdk_parse_extent_line(line + start, end - start, descriptor);
    }

    equal_pos = start;
    while ((equal_pos < end) && (line[equal_pos] != '=')) {
        equal_pos += 1U;
    }
    if (equal_pos >= end) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    value_start = equal_pos + 1U;
    {
        size_t key_end = vmdk_trim_right(line + start, equal_pos - start);

        if ((key_end == 0U) || (key_end >= sizeof(key))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        for (index = 0U; index < key_end; ++index) {
            char lowered = vmdk_ascii_lower(line[start + index]);

            if (vmdk_is_ascii_space(lowered) || vmdk_value_has_control(&lowered, 1U)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            key[index] = lowered;
        }
        key[key_end] = '\0';
    }

    value_start = vmdk_trim_left(line + value_start, end - value_start) + value_start;
    value_end = vmdk_trim_right(line + value_start, end - value_start) + value_start;
    if (value_start >= value_end) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (line[value_start] == '"') {
        if ((value_end - value_start) < 2U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        value_start += 1U;
        value_end -= 1U;
        if (line[value_end] != '"') {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        value_length = value_end - value_start;
        for (index = 0U; index < value_length; ++index) {
            if (line[value_start + index] == '"') {
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
    } else {
        for (index = value_start; index < value_end; ++index) {
            if ((line[index] == '"') || vmdk_is_ascii_space(line[index])) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
        value_length = value_end - value_start;
    }
    if (value_length >= sizeof(value)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vmdk_value_has_control(line + value_start, value_length)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    memcpy(value, line + value_start, value_length);
    value[value_length] = '\0';

    if (strcmp(key, "version") == 0) {
        uint32_t version = 0U;

        if ((*seen_mask & 1U) != 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (!vmdk_parse_u32_decimal(value, value_length, &version)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        descriptor->version = version;
        *seen_mask |= 1U;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "cid") == 0) {
        if ((*seen_mask & 2U) != 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (!vmdk_parse_hex32(value, value_length, &descriptor->cid)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        *seen_mask |= 2U;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "parentcid") == 0) {
        if ((*seen_mask & 4U) != 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (!vmdk_parse_hex32(value, value_length, &descriptor->parent_cid)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        *seen_mask |= 4U;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "createtype") == 0) {
        if ((*seen_mask & 8U) != 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if ((value_length == 0U) || (value_length >= sizeof(descriptor->create_type))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        for (index = 0U; index < value_length; ++index) {
            descriptor->create_type[index] = vmdk_ascii_lower(value[index]);
        }
        descriptor->create_type[value_length] = '\0';
        *seen_mask |= 8U;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "encoding") == 0) {
        if (*seen_encoding != 0) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        *seen_encoding = 1;
        descriptor->has_encoding = 1;
        for (index = 0U; index < value_length; ++index) {
            value[index] = vmdk_ascii_lower(value[index]);
        }
        if ((strcmp(value, "utf-8") != 0) && (strcmp(value, "utf8") != 0)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "parentfilenamehint") == 0) {
        if (*seen_parent_hint != 0) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        *seen_parent_hint = 1;
        if ((value_length == 0U) || (value_length >= sizeof(descriptor->parent_file_name_hint))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        memcpy(descriptor->parent_file_name_hint, value, value_length);
        descriptor->parent_file_name_hint[value_length] = '\0';
        descriptor->has_parent_file_hint = 1;
        return IMG_STATUS_OK;
    }
    if (strcmp(key, "changetrackpath") == 0) {
        if (*seen_change_track != 0) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        *seen_change_track = 1;
        if (value_length == 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        descriptor->has_change_track_path = 1;
        return IMG_STATUS_OK;
    }
    if (strncmp(key, "ddb.", 4U) == 0) {
        status = vmdk_parse_ddb_value(&descriptor->ddb, key, value, value_length);
        return status;
    }
    return IMG_STATUS_LAYOUT_ERROR;
}

img_status vmdk_descriptor_parse(
    const char* text,
    size_t length,
    vmdk_descriptor* out_descriptor)
{
    vmdk_descriptor parsed;
    unsigned seen_mask = 0U;
    int seen_encoding = 0;
    int seen_parent_hint = 0;
    int seen_change_track = 0;
    size_t position = 0U;
    img_status status;

    if ((text == NULL) || (out_descriptor == NULL) || (length == 0U) ||
        (length > VMDK_DESCRIPTOR_MAX_BYTES)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((length >= 3U) &&
        (((unsigned char)text[0] == 0xefU) &&
         ((unsigned char)text[1] == 0xbbU) &&
         ((unsigned char)text[2] == 0xbfU))) {
        text += 3;
        length -= 3U;
        if (length == 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    /* QEMU 5.2 writes standalone descriptors as a fixed 10 KiB block padded
     * after the last line (space padding in some outputs, NUL padding in
     * others).  Strip only trailing whitespace/NUL; real over-long content
     * lines stay subject to the line cap and internal NULs are still rejected. */
    while ((length > 0U) &&
           ((text[length - 1U] == '\0') || (text[length - 1U] == ' ') ||
            (text[length - 1U] == '\t') || (text[length - 1U] == '\r') ||
            (text[length - 1U] == '\n'))) {
        length -= 1U;
    }
    if (length == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    {
        size_t index;

        for (index = 0U; index < length; ++index) {
            unsigned char byte = (unsigned char)text[index];

            if ((byte == 0U) || ((byte < 0x20U) && (byte != '\n') &&
                                 (byte != '\r') && (byte != '\t'))) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
    }

    vmdk_descriptor_init(&parsed);
    while (position < length) {
        size_t line_end = position;
        size_t line_length;

        while ((line_end < length) && (text[line_end] != '\n')) {
            line_end += 1U;
        }
        line_length = line_end - position;
        if ((line_length > 0U) && (text[position + line_length - 1U] == '\r')) {
            line_length -= 1U;
        }
        if (line_length > VMDK_DESCRIPTOR_LINE_MAX) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = vmdk_parse_descriptor_line(
            text + position,
            line_length,
            &parsed,
            &seen_mask,
            &seen_encoding,
            &seen_parent_hint,
            &seen_change_track);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        position = (line_end < length) ? (line_end + 1U) : length;
    }

    if (seen_mask != 0x0fU) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (parsed.extent_count == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (parsed.cid == VMDK_CID_NO_PARENT) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *out_descriptor = parsed;
    return IMG_STATUS_OK;
}

typedef struct vmdk_text_writer {
    char* buffer;
    size_t capacity;
    size_t length;
    int overflow;
} vmdk_text_writer;

static void vmdk_writer_append(vmdk_text_writer* writer, const char* format, ...)
{
    va_list arguments;
    int written;
    size_t remaining;

    if (writer->overflow != 0) {
        return;
    }
    remaining = writer->capacity - writer->length;
    va_start(arguments, format);
    written = vsnprintf(writer->buffer + writer->length, remaining, format, arguments);
    va_end(arguments);
    if ((written < 0) || ((size_t)written >= remaining)) {
        writer->overflow = 1;
        return;
    }
    writer->length += (size_t)written;
}

img_status vmdk_descriptor_generate(
    const vmdk_descriptor* descriptor,
    char* buffer,
    size_t capacity,
    size_t* out_length)
{
    vmdk_text_writer writer;
    uint32_t index;
    char uuid_text[37];

    if ((descriptor == NULL) || (buffer == NULL) || (capacity == 0U) ||
        (out_length == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    writer.buffer = buffer;
    writer.capacity = capacity;
    writer.length = 0U;
    writer.overflow = 0;

    vmdk_writer_append(&writer, "# Disk DescriptorFile\n");
    vmdk_writer_append(&writer, "version=%u\n", (unsigned)descriptor->version);
    vmdk_writer_append(&writer, "encoding=\"UTF-8\"\n");
    vmdk_writer_append(&writer, "CID=%08x\n", (unsigned)descriptor->cid);
    vmdk_writer_append(&writer, "parentCID=%08x\n", (unsigned)descriptor->parent_cid);
    vmdk_writer_append(
        &writer,
        "createType=\"%s\"\n",
        descriptor->create_type);
    if ((descriptor->has_parent_file_hint != 0) &&
        (descriptor->parent_file_name_hint[0] != '\0')) {
        vmdk_writer_append(
            &writer,
            "parentFileNameHint=\"%s\"\n",
            descriptor->parent_file_name_hint);
    }
    vmdk_writer_append(&writer, "\n# Extent description\n");
    for (index = 0U; index < descriptor->extent_count; ++index) {
        const vmdk_extent_desc* extent = &descriptor->extents[index];
        const char* access_text;

        if (extent->access == VMDK_ACCESS_RW) {
            access_text = "RW";
        } else if (extent->access == VMDK_ACCESS_RDONLY) {
            access_text = "RDONLY";
        } else {
            access_text = "NOACCESS";
        }
        vmdk_writer_append(
            &writer,
            "%s %llu %s \"%s\"",
            access_text,
            (unsigned long long)extent->size_sectors,
            extent->type,
            extent->filename);
        if (extent->has_offset != 0) {
            vmdk_writer_append(
                &writer,
                " %llu",
                (unsigned long long)extent->offset_sectors);
        }
        vmdk_writer_append(&writer, "\n");
    }

    vmdk_writer_append(&writer, "\n# The Disk Data Base\n#DDB\n\n");
    if (descriptor->ddb.has_virtual_hw_version != 0) {
        vmdk_writer_append(
            &writer,
            "ddb.virtualHWVersion = \"%u\"\n",
            (unsigned)descriptor->ddb.virtual_hw_version);
    }
    if (descriptor->ddb.has_adapter_type != 0) {
        vmdk_writer_append(
            &writer,
            "ddb.adapterType = \"%s\"\n",
            descriptor->ddb.adapter_type);
    }
    if (descriptor->ddb.has_cylinders != 0) {
        vmdk_writer_append(
            &writer,
            "ddb.geometry.cylinders = \"%llu\"\n",
            (unsigned long long)descriptor->ddb.cylinders);
    }
    if (descriptor->ddb.has_heads != 0) {
        vmdk_writer_append(
            &writer,
            "ddb.geometry.heads = \"%llu\"\n",
            (unsigned long long)descriptor->ddb.heads);
    }
    if (descriptor->ddb.has_sectors != 0) {
        vmdk_writer_append(
            &writer,
            "ddb.geometry.sectors = \"%llu\"\n",
            (unsigned long long)descriptor->ddb.sectors);
    }
    if (descriptor->ddb.has_tools_version != 0) {
        vmdk_writer_append(
            &writer,
            "ddb.toolsVersion = \"%llu\"\n",
            (unsigned long long)descriptor->ddb.tools_version);
    }
    if (descriptor->ddb.has_uuid_image != 0) {
        vmdk_format_uuid(descriptor->ddb.uuid_image, uuid_text);
        vmdk_writer_append(&writer, "ddb.uuid.image = \"%s\"\n", uuid_text);
    }
    if (descriptor->ddb.has_uuid_parent != 0) {
        vmdk_format_uuid(descriptor->ddb.uuid_parent, uuid_text);
        vmdk_writer_append(&writer, "ddb.uuid.parent = \"%s\"\n", uuid_text);
    }
    if (descriptor->ddb.has_uuid_modification != 0) {
        vmdk_format_uuid(descriptor->ddb.uuid_modification, uuid_text);
        vmdk_writer_append(&writer, "ddb.uuid.modification = \"%s\"\n", uuid_text);
    }
    if (descriptor->ddb.has_uuid_parentmodification != 0) {
        vmdk_format_uuid(descriptor->ddb.uuid_parentmodification, uuid_text);
        vmdk_writer_append(
            &writer,
            "ddb.uuid.parentmodification = \"%s\"\n",
            uuid_text);
    }

    if (writer.overflow != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *out_length = writer.length;
    return IMG_STATUS_OK;
}

static int vmdk_is_path_separator(char value)
{
    return (value == '/') || (value == '\\');
}

static int vmdk_equals_ascii_ci_n(const char* text, size_t length, const char* word)
{
    size_t word_length = strlen(word);
    size_t index;

    if (length != word_length) {
        return 0;
    }
    for (index = 0U; index < length; ++index) {
        if (vmdk_ascii_lower(text[index]) != word[index]) {
            return 0;
        }
    }
    return 1;
}

static int vmdk_component_is_reserved_device(const char* component, size_t length)
{
    size_t base_length = 0U;

    while ((base_length < length) && (component[base_length] != '.')) {
        base_length += 1U;
    }
    if ((vmdk_equals_ascii_ci_n(component, base_length, "con") != 0) ||
        (vmdk_equals_ascii_ci_n(component, base_length, "prn") != 0) ||
        (vmdk_equals_ascii_ci_n(component, base_length, "aux") != 0) ||
        (vmdk_equals_ascii_ci_n(component, base_length, "nul") != 0)) {
        return 1;
    }
    if ((base_length == 4U) &&
        ((vmdk_equals_ascii_ci_n(component, 3U, "com") != 0) ||
         (vmdk_equals_ascii_ci_n(component, 3U, "lpt") != 0)) &&
        (component[3] >= '1') && (component[3] <= '9')) {
        return 1;
    }
    return 0;
}

int vmdk_path_names_equal(const char* left, const char* right)
{
    if ((left == NULL) || (right == NULL)) {
        return 0;
    }
#if defined(_WIN32)
    while ((*left != '\0') && (*right != '\0')) {
        if (vmdk_ascii_lower(*left) != vmdk_ascii_lower(*right)) {
            return 0;
        }
        left += 1;
        right += 1;
    }
    return (*left == '\0') && (*right == '\0');
#else
    return strcmp(left, right) == 0;
#endif
}

int vmdk_text_equals_ascii_ci(const char* left, const char* right)
{
    if ((left == NULL) || (right == NULL)) {
        return 0;
    }
    while ((*left != '\0') && (*right != '\0')) {
        if (vmdk_ascii_lower(*left) != vmdk_ascii_lower(*right)) {
            return 0;
        }
        left += 1;
        right += 1;
    }
    return (*left == '\0') && (*right == '\0');
}

img_status vmdk_path_extract_basename(
    const char* path,
    char* out,
    size_t out_capacity)
{
    const char* base = path;
    const char* cursor;
    size_t length;
    size_t index;

    if ((path == NULL) || (out == NULL) || (out_capacity == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    for (cursor = path; *cursor != '\0'; ++cursor) {
        if (vmdk_is_path_separator(*cursor)) {
            base = cursor + 1;
        }
    }
    length = strlen(base);
    if ((length == 0U) || (length >= out_capacity)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0U; index < length; ++index) {
        unsigned char byte = (unsigned char)base[index];

        if ((byte < 0x20U) || (byte == 0x7fU) || (byte == '"') || (byte == ':')) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    }
    memcpy(out, base, length);
    out[length] = '\0';
    return IMG_STATUS_OK;
}

img_status vmdk_path_join_directory(
    const char* main_path,
    const char* relative_path,
    char* out,
    size_t out_capacity)
{
    size_t main_length;
    size_t relative_length;
    size_t directory_length = 0U;
    size_t index;
    size_t total_length;

    if ((main_path == NULL) || (relative_path == NULL) || (out == NULL) ||
        (out_capacity == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    main_length = strlen(main_path);
    relative_length = strlen(relative_path);
    if (relative_length == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    for (index = 0U; index < main_length; ++index) {
        if (vmdk_is_path_separator(main_path[index])) {
            directory_length = index + 1U;
        }
    }
    total_length = directory_length + relative_length;
    if (total_length >= out_capacity) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (directory_length > 0U) {
        memcpy(out, main_path, directory_length);
    }
    memcpy(out + directory_length, relative_path, relative_length);
    out[total_length] = '\0';
    return IMG_STATUS_OK;
}

img_status vmdk_path_resolve_relative(
    const char* descriptor_path,
    const char* filename,
    char* out,
    size_t out_capacity)
{
    char normalized[VMDK_EXTENT_FILENAME_MAX];
    uint16_t component_starts[VMDK_EXTENT_FILENAME_MAX];
    size_t filename_length;
    size_t normalized_length = 0U;
    size_t component_count = 0U;
    size_t position = 0U;

    if ((descriptor_path == NULL) || (filename == NULL) || (out == NULL) ||
        (out_capacity == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    filename_length = strlen(filename);
    if ((filename_length == 0U) ||
        (filename_length >= (size_t)sizeof(normalized))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vmdk_is_path_separator(filename[0]) != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    while (position < filename_length) {
        const char* component = filename + position;
        size_t component_length = 0U;
        size_t index;

        while (((position + component_length) < filename_length) &&
               (vmdk_is_path_separator(component[component_length]) == 0)) {
            component_length += 1U;
        }
        if (component_length == 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        for (index = 0U; index < component_length; ++index) {
            unsigned char byte = (unsigned char)component[index];

            if ((byte < 0x20U) || (byte == 0x7fU) || (byte == '"') ||
                (byte == ':')) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
        if ((component_length == 1U) && (component[0] == '.')) {
            /* Current-directory component is normalized away. */
        } else if ((component_length == 2U) && (component[0] == '.') &&
                   (component[1] == '.')) {
            if (component_count == 0U) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            component_count -= 1U;
            if (component_count == 0U) {
                normalized_length = 0U;
            } else {
                normalized_length =
                    (size_t)component_starts[component_count] - 1U;
            }
        } else {
            if (vmdk_component_is_reserved_device(component, component_length) != 0) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            if (component_count > 0U) {
                if ((normalized_length + 1U) >= sizeof(normalized)) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                normalized[normalized_length] = '/';
                normalized_length += 1U;
            }
            if ((normalized_length + component_length) >= sizeof(normalized)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            component_starts[component_count] = (uint16_t)normalized_length;
            memcpy(normalized + normalized_length, component, component_length);
            normalized_length += component_length;
            component_count += 1U;
        }
        if ((position + component_length) >= filename_length) {
            position = filename_length;
        } else {
            position += component_length + 1U;
            if (position >= filename_length) {
                /* Trailing separator. */
                return IMG_STATUS_LAYOUT_ERROR;
            }
        }
    }
    if ((component_count == 0U) || (normalized_length == 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    normalized[normalized_length] = '\0';
    return vmdk_path_join_directory(
        descriptor_path,
        normalized,
        out,
        out_capacity);
}

static int vmdk_is_ascii_alpha(char value)
{
    return ((value >= 'a') && (value <= 'z')) ||
           ((value >= 'A') && (value <= 'Z'));
}

img_status vmdk_path_normalize_identity(
    const char* path,
    char* out,
    size_t out_capacity)
{
    char converted[VMDK_PATH_MAX];
    uint16_t component_starts[VMDK_EXTENT_FILENAME_MAX];
    size_t component_lengths[VMDK_EXTENT_FILENAME_MAX];
    size_t component_count = 0U;
    size_t length;
    size_t position = 0U;
    size_t output_length = 0U;
    int prefix_drive = 0;
    int prefix_root = 0;
    size_t index;

    if ((path == NULL) || (out == NULL) || (out_capacity == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    length = strlen(path);
    if ((length == 0U) || (length >= sizeof(converted))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    for (index = 0U; index < length; ++index) {
        converted[index] = vmdk_is_path_separator(path[index]) ? '/' : path[index];
    }
    converted[length] = '\0';

    if ((length >= 2U) && (vmdk_is_ascii_alpha(converted[0]) != 0) &&
        (converted[1] == ':')) {
        prefix_drive = 1;
        position = 2U;
        if ((position < length) && (converted[position] == '/')) {
            prefix_root = 1;
            position += 1U;
        }
    } else if ((length >= 2U) && (converted[0] == '/') && (converted[1] == '/')) {
        prefix_root = 1;
        position = 2U;
    } else if ((length >= 1U) && (converted[0] == '/')) {
        prefix_root = 1;
        position = 1U;
    }

    while (position < length) {
        size_t start = position;
        size_t component_length;

        while ((position < length) && (converted[position] != '/')) {
            position += 1U;
        }
        component_length = position - start;
        if (position < length) {
            position += 1U;
        }
        if (component_length == 0U) {
            continue;
        }
        if ((component_length == 1U) && (converted[start] == '.')) {
            continue;
        }
        if ((component_length == 2U) && (converted[start] == '.') &&
            (converted[start + 1U] == '.')) {
            if (component_count > 0U) {
                component_count -= 1U;
            }
            continue;
        }
        if (component_count >= (size_t)(sizeof(component_starts) /
                                        sizeof(component_starts[0]))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        component_starts[component_count] = (uint16_t)start;
        component_lengths[component_count] = component_length;
        component_count += 1U;
    }

    if (prefix_drive != 0) {
        if (output_length + 2U >= out_capacity) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        out[output_length] = vmdk_ascii_lower(converted[0]);
        out[output_length + 1U] = ':';
        output_length += 2U;
        if (prefix_root != 0) {
            out[output_length] = '/';
            output_length += 1U;
        }
    } else if (prefix_root != 0) {
        if (output_length + 1U >= out_capacity) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        out[output_length] = '/';
        output_length += 1U;
        if ((length >= 2U) && (converted[0] == '/') && (converted[1] == '/')) {
            if (output_length + 1U >= out_capacity) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            out[output_length] = '/';
            output_length += 1U;
        }
    }
    for (index = 0U; index < component_count; ++index) {
        size_t start = (size_t)component_starts[index];
        size_t component_length = component_lengths[index];

        if ((index > 0U) && (output_length > 0U)) {
            if (output_length + 1U >= out_capacity) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            out[output_length] = '/';
            output_length += 1U;
        }
        if (output_length + component_length >= out_capacity) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        memcpy(out + output_length, converted + start, component_length);
        output_length += component_length;
    }
    if (output_length == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    out[output_length] = '\0';
    return IMG_STATUS_OK;
}

static int vmdk_path_prefix_equal(
    const char* left,
    const char* right,
    size_t length)
{
    size_t index;

    for (index = 0U; index < length; ++index) {
        char left_char = left[index];
        char right_char = right[index];

#if defined(_WIN32)
        left_char = vmdk_ascii_lower(left_char);
        right_char = vmdk_ascii_lower(right_char);
#endif
        if (left_char != right_char) {
            return 0;
        }
    }
    return 1;
}

img_status vmdk_path_relative_from_directory(
    const char* child_path,
    const char* parent_path,
    char* out,
    size_t out_capacity)
{
    char child_normalized[VMDK_PATH_MAX];
    char parent_normalized[VMDK_PATH_MAX];
    char resolved_identity[VMDK_PATH_MAX];
    char check_identity[VMDK_PATH_MAX];
    size_t child_directory_length = 0U;
    size_t index;
    size_t relative_length;
    img_status status;

    if ((child_path == NULL) || (parent_path == NULL) || (out == NULL) ||
        (out_capacity == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vmdk_path_normalize_identity(
        child_path,
        child_normalized,
        sizeof(child_normalized));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_path_normalize_identity(
        parent_path,
        parent_normalized,
        sizeof(parent_normalized));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    for (index = 0U; child_normalized[index] != '\0'; ++index) {
        if (child_normalized[index] == '/') {
            child_directory_length = index + 1U;
        }
    }
    if (strlen(parent_normalized) < child_directory_length) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((child_directory_length > 0U) &&
        (vmdk_path_prefix_equal(
             child_normalized,
             parent_normalized,
             child_directory_length) == 0)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    relative_length = strlen(parent_normalized) - child_directory_length;
    if ((relative_length == 0U) || (relative_length >= out_capacity)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    {
        const char* relative = parent_normalized + child_directory_length;

        if ((relative[0] == '/') ||
            ((relative[0] == '.') && (relative[1] == '.'))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        memcpy(out, relative, relative_length + 1U);
    }
    /* The generated hint must resolve back to the same parent through the
     * same relative-path policy used when opening descriptors. */
    status = vmdk_path_resolve_relative(
        child_path,
        out,
        resolved_identity,
        sizeof(resolved_identity));
    if (status != IMG_STATUS_OK) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vmdk_path_normalize_identity(
        resolved_identity,
        check_identity,
        sizeof(check_identity));
    if (status != IMG_STATUS_OK) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vmdk_path_names_equal(check_identity, parent_normalized) == 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_descriptor_patch_cid(
    unsigned char* text,
    size_t length,
    uint32_t cid,
    size_t* out_offset)
{
    size_t position = 0U;

    if ((text == NULL) || (length == 0U) || (out_offset == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    while (position < length) {
        size_t line_end = position;
        size_t line_length;
        size_t start;
        size_t end;
        size_t equal_pos;
        size_t key_end;
        size_t value_start;
        size_t value_length;

        while ((line_end < length) && (text[line_end] != '\n')) {
            line_end += 1U;
        }
        line_length = line_end - position;
        if ((line_length > 0U) && (text[position + line_length - 1U] == '\r')) {
            line_length -= 1U;
        }
        start = position;
        while ((start < (position + line_length)) &&
               vmdk_is_ascii_space((char)text[start])) {
            start += 1U;
        }
        end = position + line_length;
        while ((end > start) && vmdk_is_ascii_space((char)text[end - 1U])) {
            end -= 1U;
        }
        if ((start < end) && (text[start] != '#')) {
            equal_pos = start;
            while ((equal_pos < end) && (text[equal_pos] != '=')) {
                equal_pos += 1U;
            }
            if (equal_pos < end) {
                key_end = equal_pos;
                while ((key_end > start) &&
                       vmdk_is_ascii_space((char)text[key_end - 1U])) {
                    key_end -= 1U;
                }
                if (((key_end - start) == 3U) &&
                    (vmdk_ascii_lower((char)text[start]) == 'c') &&
                    (vmdk_ascii_lower((char)text[start + 1U]) == 'i') &&
                    (vmdk_ascii_lower((char)text[start + 2U]) == 'd')) {
                    size_t index;

                    value_start = equal_pos + 1U;
                    while ((value_start < end) &&
                           vmdk_is_ascii_space((char)text[value_start])) {
                        value_start += 1U;
                    }
                    if ((value_start < end) && (text[value_start] == '"')) {
                        value_start += 1U;
                        if ((end <= value_start) || (text[end - 1U] != '"')) {
                            return IMG_STATUS_LAYOUT_ERROR;
                        }
                        end -= 1U;
                    } else {
                        while ((end > value_start) &&
                               vmdk_is_ascii_space((char)text[end - 1U])) {
                            end -= 1U;
                        }
                    }
                    value_length = end - value_start;
                    if (value_length != 8U) {
                        return IMG_STATUS_LAYOUT_ERROR;
                    }
                    for (index = 0U; index < 8U; ++index) {
                        if (vmdk_hex_digit((char)text[value_start + index]) < 0) {
                            return IMG_STATUS_LAYOUT_ERROR;
                        }
                    }
                    {
                        char hex[9];

                        (void)snprintf(hex, sizeof(hex), "%08x", (unsigned)cid);
                        memcpy(text + value_start, hex, 8U);
                    }
                    *out_offset = value_start;
                    return IMG_STATUS_OK;
                }
            }
        }
        position = (line_end < length) ? (line_end + 1U) : length;
    }
    return IMG_STATUS_LAYOUT_ERROR;
}

img_status vmdk_descriptor_patch_extent_size(
    const unsigned char* text,
    size_t length,
    uint64_t new_size_sectors,
    unsigned char* out,
    size_t out_capacity,
    size_t* out_length)
{
    size_t position = 0U;
    size_t new_number_length = 0U;
    char new_number[32];

    if ((text == NULL) || (length == 0U) || (out == NULL) ||
        (out_length == NULL) || (new_size_sectors == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    (void)snprintf(
        new_number,
        sizeof(new_number),
        "%llu",
        (unsigned long long)new_size_sectors);
    new_number_length = strlen(new_number);

    while (position < length) {
        size_t line_end = position;
        size_t line_length;
        size_t start;
        size_t end;
        size_t token_start;
        size_t token_end;

        while ((line_end < length) && (text[line_end] != '\n')) {
            line_end += 1U;
        }
        line_length = line_end - position;
        if ((line_length > 0U) && (text[position + line_length - 1U] == '\r')) {
            line_length -= 1U;
        }
        start = position;
        end = position + line_length;
        while ((start < end) && vmdk_is_ascii_space((char)text[start])) {
            start += 1U;
        }
        if ((start < end) && (text[start] != '#')) {
            token_start = start;
            while ((token_start < end) &&
                   !vmdk_is_ascii_space((char)text[token_start])) {
                token_start += 1U;
            }
            token_end = token_start;
            if (((token_end - start) == 2U) &&
                (vmdk_ascii_lower((char)text[start]) == 'r') &&
                (vmdk_ascii_lower((char)text[start + 1U]) == 'w')) {
                size_t size_start;
                size_t size_end;
                size_t suffix_length;
                size_t total_length;
                size_t index;
                uint64_t parsed = 0U;

                size_start = token_end;
                while ((size_start < end) &&
                       vmdk_is_ascii_space((char)text[size_start])) {
                    size_start += 1U;
                }
                size_end = size_start;
                while ((size_end < end) &&
                       !vmdk_is_ascii_space((char)text[size_end])) {
                    size_end += 1U;
                }
                if (size_start == size_end) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                for (index = size_start; index < size_end; ++index) {
                    if ((text[index] < '0') || (text[index] > '9')) {
                        return IMG_STATUS_LAYOUT_ERROR;
                    }
                    if (parsed > ((UINT64_MAX - (uint64_t)(text[index] - '0')) / 10U)) {
                        return IMG_STATUS_LAYOUT_ERROR;
                    }
                    parsed = (parsed * 10U) + (uint64_t)(text[index] - '0');
                }
                if (parsed == 0U) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                suffix_length = length - size_end;
                if (size_start > (SIZE_MAX - new_number_length) ||
                    ((size_start + new_number_length) >
                     (SIZE_MAX - suffix_length))) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                total_length = size_start + new_number_length + suffix_length;
                if (total_length > out_capacity) {
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                memcpy(out, text, size_start);
                memcpy(out + size_start, new_number, new_number_length);
                memcpy(
                    out + size_start + new_number_length,
                    text + size_end,
                    suffix_length);
                *out_length = total_length;
                return IMG_STATUS_OK;
            }
        }
        position = (line_end < length) ? (line_end + 1U) : length;
    }
    return IMG_STATUS_LAYOUT_ERROR;
}
