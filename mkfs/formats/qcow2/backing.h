#ifndef YUMEDISK_BACKING_H
#define YUMEDISK_BACKING_H

#include <img/img_status.h>

#include <stdint.h>

#define BACKING_NAME_MAX 1023u
#define BACKING_CHAIN_MAX_DEPTH 16u

typedef enum backing_format_kind {
    BACKING_FORMAT_NONE = 0,
    BACKING_FORMAT_RAW = 1,
    BACKING_FORMAT_QCOW2 = 2
} backing_format_kind;

/*
 * Format-level backing reference parsed from a QCOW2 v3 header.  It stores
 * only the raw backing name bytes (not NUL terminated) and the declared
 * backing format; path policy and file opening happen outside this model.
 */
typedef struct backing_reference {
    int present;
    uint8_t name[BACKING_NAME_MAX];
    uint32_t name_size;
    backing_format_kind format;
} backing_reference;

img_status backing_format_parse(
    const uint8_t* data,
    uint32_t length,
    backing_format_kind* out_format);

const char* backing_format_name(backing_format_kind format);

#endif
