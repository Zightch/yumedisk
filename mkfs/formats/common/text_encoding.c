#include "text_encoding.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <limits.h>
    #include <windows.h>
#else
    #include <errno.h>
    #include <iconv.h>
#endif

typedef struct mkfs_text_encoding_alias {
    const char* name;
    mkfs_text_encoding encoding;
} mkfs_text_encoding_alias;

static const mkfs_text_encoding_alias kEncodingAliases[] = {
    { "utf-8", MKFS_TEXT_ENCODING_UTF8 },
    { "utf8", MKFS_TEXT_ENCODING_UTF8 },
    { "gbk", MKFS_TEXT_ENCODING_GBK },
    { "cp936", MKFS_TEXT_ENCODING_GBK },
    { "windows-936", MKFS_TEXT_ENCODING_GBK },
    { "ms936", MKFS_TEXT_ENCODING_GBK },
    { "big5", MKFS_TEXT_ENCODING_BIG5 },
    { "windows-950", MKFS_TEXT_ENCODING_BIG5 },
    { "shift_jis", MKFS_TEXT_ENCODING_SHIFT_JIS },
    { "shift-jis", MKFS_TEXT_ENCODING_SHIFT_JIS },
    { "sjis", MKFS_TEXT_ENCODING_SHIFT_JIS },
    { "cp932", MKFS_TEXT_ENCODING_SHIFT_JIS },
    { "windows-932", MKFS_TEXT_ENCODING_SHIFT_JIS },
    { "windows-31j", MKFS_TEXT_ENCODING_SHIFT_JIS },
    { "windows-1252", MKFS_TEXT_ENCODING_WINDOWS_1252 },
    { "cp1252", MKFS_TEXT_ENCODING_WINDOWS_1252 },
    { "windows1252", MKFS_TEXT_ENCODING_WINDOWS_1252 },
    { "windows_1252", MKFS_TEXT_ENCODING_WINDOWS_1252 },
    { "ascii", MKFS_TEXT_ENCODING_ASCII },
    { "us-ascii", MKFS_TEXT_ENCODING_ASCII }
};

img_status mkfs_text_encoding_resolve(
    const char* name,
    size_t name_length,
    mkfs_text_encoding* out_encoding)
{
    char lowered[65];
    size_t index;

    if ((name == NULL) || (out_encoding == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((name_length == 0U) || (name_length >= sizeof(lowered))) {
        return IMG_STATUS_UNSUPPORTED;
    }
    for (index = 0U; index < name_length; ++index) {
        char value = name[index];

        if ((value >= 'A') && (value <= 'Z')) {
            value = (char)(value + ('a' - 'A'));
        }
        if (!(((value >= 'a') && (value <= 'z')) ||
              ((value >= '0') && (value <= '9')) ||
              (value == '-') || (value == '_'))) {
            return IMG_STATUS_UNSUPPORTED;
        }
        lowered[index] = value;
    }
    lowered[name_length] = '\0';
    for (index = 0U;
         index < (sizeof(kEncodingAliases) / sizeof(kEncodingAliases[0]));
         ++index) {
        if (strcmp(lowered, kEncodingAliases[index].name) == 0) {
            *out_encoding = kEncodingAliases[index].encoding;
            return IMG_STATUS_OK;
        }
    }
    return IMG_STATUS_UNSUPPORTED;
}

static int mkfs_text_utf8_valid(const unsigned char* data, size_t length)
{
    size_t index = 0U;

    while (index < length) {
        unsigned char lead = data[index];

        if (lead < 0x80U) {
            index += 1U;
            continue;
        }
        if ((lead >= 0xc2U) && (lead <= 0xdfU)) {
            if ((index + 1U >= length) ||
                ((data[index + 1U] & 0xc0U) != 0x80U)) {
                return 0;
            }
            index += 2U;
            continue;
        }
        if (lead == 0xe0U) {
            if ((index + 2U >= length) ||
                (data[index + 1U] < 0xa0U) ||
                (data[index + 1U] > 0xbfU) ||
                ((data[index + 2U] & 0xc0U) != 0x80U)) {
                return 0;
            }
            index += 3U;
            continue;
        }
        if (((lead >= 0xe1U) && (lead <= 0xecU)) ||
            ((lead >= 0xeeU) && (lead <= 0xefU))) {
            if ((index + 2U >= length) ||
                ((data[index + 1U] & 0xc0U) != 0x80U) ||
                ((data[index + 2U] & 0xc0U) != 0x80U)) {
                return 0;
            }
            index += 3U;
            continue;
        }
        if (lead == 0xedU) {
            if ((index + 2U >= length) ||
                (data[index + 1U] < 0x80U) ||
                (data[index + 1U] > 0x9fU) ||
                ((data[index + 2U] & 0xc0U) != 0x80U)) {
                return 0;
            }
            index += 3U;
            continue;
        }
        if (lead == 0xf0U) {
            if ((index + 3U >= length) ||
                (data[index + 1U] < 0x90U) ||
                (data[index + 1U] > 0xbfU) ||
                ((data[index + 2U] & 0xc0U) != 0x80U) ||
                ((data[index + 3U] & 0xc0U) != 0x80U)) {
                return 0;
            }
            index += 4U;
            continue;
        }
        if ((lead >= 0xf1U) && (lead <= 0xf3U)) {
            if ((index + 3U >= length) ||
                ((data[index + 1U] & 0xc0U) != 0x80U) ||
                ((data[index + 2U] & 0xc0U) != 0x80U) ||
                ((data[index + 3U] & 0xc0U) != 0x80U)) {
                return 0;
            }
            index += 4U;
            continue;
        }
        if (lead == 0xf4U) {
            if ((index + 3U >= length) ||
                (data[index + 1U] < 0x80U) ||
                (data[index + 1U] > 0x8fU) ||
                ((data[index + 2U] & 0xc0U) != 0x80U) ||
                ((data[index + 3U] & 0xc0U) != 0x80U)) {
                return 0;
            }
            index += 4U;
            continue;
        }
        return 0;
    }
    return 1;
}

static img_status mkfs_text_copy_utf8(
    const unsigned char* input,
    size_t input_length,
    char** out_utf8,
    size_t* out_length)
{
    char* copy;

    if (input_length == SIZE_MAX) {
        return IMG_STATUS_NO_MEMORY;
    }
    copy = (char*)malloc(input_length + 1U);
    if (copy == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    if (input_length > 0U) {
        memcpy(copy, input, input_length);
    }
    copy[input_length] = '\0';
    *out_utf8 = copy;
    *out_length = input_length;
    return IMG_STATUS_OK;
}

#if defined(_WIN32)

static img_status mkfs_text_decode_windows(
    UINT code_page,
    const unsigned char* input,
    size_t input_length,
    char** out_utf8,
    size_t* out_length)
{
    int wide_length;
    wchar_t* wide = NULL;
    int utf8_length;
    char* utf8 = NULL;

    if (input_length > (size_t)INT_MAX) {
        return IMG_STATUS_UNSUPPORTED;
    }
    wide_length = MultiByteToWideChar(
        code_page,
        MB_ERR_INVALID_CHARS,
        (LPCCH)input,
        (int)input_length,
        NULL,
        0);
    if (wide_length <= 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    wide = (wchar_t*)malloc((size_t)wide_length * sizeof(wchar_t));
    if (wide == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    if (MultiByteToWideChar(
            code_page,
            MB_ERR_INVALID_CHARS,
            (LPCCH)input,
            (int)input_length,
            wide,
            wide_length) != wide_length) {
        free(wide);
        return IMG_STATUS_UNSUPPORTED;
    }
    utf8_length = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        wide,
        wide_length,
        NULL,
        0,
        NULL,
        NULL);
    if (utf8_length <= 0) {
        free(wide);
        return IMG_STATUS_UNSUPPORTED;
    }
    utf8 = (char*)malloc((size_t)utf8_length + 1U);
    if (utf8 == NULL) {
        free(wide);
        return IMG_STATUS_NO_MEMORY;
    }
    if (WideCharToMultiByte(
            CP_UTF8,
            WC_ERR_INVALID_CHARS,
            wide,
            wide_length,
            utf8,
            utf8_length,
            NULL,
            NULL) != utf8_length) {
        free(utf8);
        free(wide);
        return IMG_STATUS_UNSUPPORTED;
    }
    free(wide);
    utf8[utf8_length] = '\0';
    *out_utf8 = utf8;
    *out_length = (size_t)utf8_length;
    return IMG_STATUS_OK;
}

#else

static img_status mkfs_text_decode_iconv(
    const char* encoding_name,
    const unsigned char* input,
    size_t input_length,
    char** out_utf8,
    size_t* out_length)
{
    iconv_t converter;
    char* buffer;
    size_t capacity;
    char* input_pointer;
    size_t input_left;
    char* output_pointer;
    size_t output_left;

    converter = iconv_open("UTF-8", encoding_name);
    if (converter == (iconv_t)-1) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (input_length > ((SIZE_MAX - 16U) / 4U)) {
        (void)iconv_close(converter);
        return IMG_STATUS_UNSUPPORTED;
    }
    capacity = (input_length * 4U) + 16U;
    buffer = (char*)malloc(capacity);
    if (buffer == NULL) {
        (void)iconv_close(converter);
        return IMG_STATUS_NO_MEMORY;
    }
    input_pointer = (char*)input;
    input_left = input_length;
    output_pointer = buffer;
    output_left = capacity - 1U;
    for (;;) {
        size_t result = iconv(
            converter,
            &input_pointer,
            &input_left,
            &output_pointer,
            &output_left);

        if (result != (size_t)-1) {
            break;
        }
        if (errno == E2BIG) {
            size_t used = (size_t)(output_pointer - buffer);
            size_t new_capacity;
            char* grown;

            if (capacity > (SIZE_MAX / 2U)) {
                free(buffer);
                (void)iconv_close(converter);
                return IMG_STATUS_NO_MEMORY;
            }
            new_capacity = capacity * 2U;
            grown = (char*)realloc(buffer, new_capacity);
            if (grown == NULL) {
                free(buffer);
                (void)iconv_close(converter);
                return IMG_STATUS_NO_MEMORY;
            }
            buffer = grown;
            output_pointer = buffer + used;
            output_left = new_capacity - used - 1U;
            capacity = new_capacity;
            continue;
        }
        free(buffer);
        (void)iconv_close(converter);
        return IMG_STATUS_UNSUPPORTED;
    }
    for (;;) {
        size_t result = iconv(
            converter,
            NULL,
            NULL,
            &output_pointer,
            &output_left);

        if (result != (size_t)-1) {
            break;
        }
        if (errno == E2BIG) {
            size_t used = (size_t)(output_pointer - buffer);
            size_t new_capacity;
            char* grown;

            if (capacity > (SIZE_MAX / 2U)) {
                free(buffer);
                (void)iconv_close(converter);
                return IMG_STATUS_NO_MEMORY;
            }
            new_capacity = capacity * 2U;
            grown = (char*)realloc(buffer, new_capacity);
            if (grown == NULL) {
                free(buffer);
                (void)iconv_close(converter);
                return IMG_STATUS_NO_MEMORY;
            }
            buffer = grown;
            output_pointer = buffer + used;
            output_left = new_capacity - used - 1U;
            capacity = new_capacity;
            continue;
        }
        free(buffer);
        (void)iconv_close(converter);
        return IMG_STATUS_UNSUPPORTED;
    }
    *output_pointer = '\0';
    *out_length = (size_t)(output_pointer - buffer);
    *out_utf8 = buffer;
    (void)iconv_close(converter);
    return IMG_STATUS_OK;
}

#endif

img_status mkfs_text_decode_utf8(
    mkfs_text_encoding encoding,
    const unsigned char* input,
    size_t input_length,
    char** out_utf8,
    size_t* out_length)
{
    if ((out_utf8 == NULL) || (out_length == NULL) ||
        ((input == NULL) && (input_length != 0U))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_utf8 = NULL;
    *out_length = 0U;
    if (input_length == 0U) {
        return mkfs_text_copy_utf8(input, 0U, out_utf8, out_length);
    }
    if (encoding == MKFS_TEXT_ENCODING_UTF8) {
        if (mkfs_text_utf8_valid(input, input_length) == 0) {
            return IMG_STATUS_UNSUPPORTED;
        }
        return mkfs_text_copy_utf8(input, input_length, out_utf8, out_length);
    }
    if (encoding == MKFS_TEXT_ENCODING_ASCII) {
        size_t index;

        for (index = 0U; index < input_length; ++index) {
            if (input[index] >= 0x80U) {
                return IMG_STATUS_UNSUPPORTED;
            }
        }
        return mkfs_text_copy_utf8(input, input_length, out_utf8, out_length);
    }
#if defined(_WIN32)
    {
        UINT code_page;

        switch (encoding) {
        case MKFS_TEXT_ENCODING_GBK:
            code_page = 936U;
            break;
        case MKFS_TEXT_ENCODING_BIG5:
            code_page = 950U;
            break;
        case MKFS_TEXT_ENCODING_SHIFT_JIS:
            code_page = 932U;
            break;
        case MKFS_TEXT_ENCODING_WINDOWS_1252:
            code_page = 1252U;
            break;
        default:
            return IMG_STATUS_UNSUPPORTED;
        }
        return mkfs_text_decode_windows(
            code_page,
            input,
            input_length,
            out_utf8,
            out_length);
    }
#else
    {
        const char* encoding_name;

        switch (encoding) {
        case MKFS_TEXT_ENCODING_GBK:
            encoding_name = "GBK";
            break;
        case MKFS_TEXT_ENCODING_BIG5:
            encoding_name = "BIG5";
            break;
        case MKFS_TEXT_ENCODING_SHIFT_JIS:
            encoding_name = "SHIFT_JIS";
            break;
        case MKFS_TEXT_ENCODING_WINDOWS_1252:
            encoding_name = "WINDOWS-1252";
            break;
        default:
            return IMG_STATUS_UNSUPPORTED;
        }
        return mkfs_text_decode_iconv(
            encoding_name,
            input,
            input_length,
            out_utf8,
            out_length);
    }
#endif
}
