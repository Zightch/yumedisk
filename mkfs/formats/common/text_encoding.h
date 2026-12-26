#ifndef YUMEDISK_MKFS_FORMATS_COMMON_TEXT_ENCODING_H
#define YUMEDISK_MKFS_FORMATS_COMMON_TEXT_ENCODING_H

#include <stddef.h>
#include <img/img_status.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum mkfs_text_encoding {
    MKFS_TEXT_ENCODING_UTF8 = 0,
    MKFS_TEXT_ENCODING_GBK,
    MKFS_TEXT_ENCODING_BIG5,
    MKFS_TEXT_ENCODING_SHIFT_JIS,
    MKFS_TEXT_ENCODING_WINDOWS_1252,
    MKFS_TEXT_ENCODING_ASCII
} mkfs_text_encoding;

/* Resolve a VMDK descriptor encoding name to its canonical encoding.
 * `name` must be non-empty and contain only [A-Za-z0-9-_]; matching is
 * ASCII case-insensitive and includes the explicit alias whitelist.
 * Unknown or malformed names return IMG_STATUS_UNSUPPORTED. */
img_status mkfs_text_encoding_resolve(
    const char* name,
    size_t name_length,
    mkfs_text_encoding* out_encoding);

/* Strictly decode `input` in `encoding` into a newly allocated UTF-8 string.
 * Invalid byte sequences return IMG_STATUS_UNSUPPORTED.  On success
 * *out_utf8 is NUL-terminated and must be freed by the caller; *out_length
 * excludes the terminator. */
img_status mkfs_text_decode_utf8(
    mkfs_text_encoding encoding,
    const unsigned char* input,
    size_t input_length,
    char** out_utf8,
    size_t* out_length);

#ifdef __cplusplus
}
#endif

#endif
