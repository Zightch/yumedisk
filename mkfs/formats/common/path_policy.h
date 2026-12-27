#ifndef YUMEDISK_MKFS_FORMATS_COMMON_PATH_POLICY_H
#define YUMEDISK_MKFS_FORMATS_COMMON_PATH_POLICY_H

#include <img/img_status.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PATH_POLICY_NAME_MAX 1023u

/*
 * Format-independent relative-path policy for external references such as
 * image backing files.  A reference is a bounded relative name rooted at the
 * directory containing the referring image:
 *   - UTF-8, printable, no NUL or control characters
 *   - '/' and '\' are both treated as separators
 *   - no leading separator, drive letter, UNC/device path, protocol or colon
 *   - no ".." component, no empty component, no Windows reserved device name
 *   - the resolved file is opened read-only without following symbolic links,
 *     junctions or other Windows reparse points inside the relative path
 *
 * Errors never carry host paths.  Policy denials return IMG_STATUS_UNSUPPORTED,
 * a missing file returns IMG_STATUS_NOT_FOUND and I/O failures return
 * IMG_STATUS_IO_ERROR.
 */

typedef struct path_identity {
    uint64_t volume;
    uint64_t file_high;
    uint64_t file_low;
} path_identity;

/* Validate and normalize a raw (not NUL-terminated) relative name.  On
 * success writes a '/'-separated relative path without "." components. */
img_status path_policy_normalize_relative(
    const uint8_t* name,
    size_t name_length,
    char* out,
    size_t out_capacity);

/* Resolve name relative to the directory of base_image_path and open the
 * result read-only with symlink/reparse-point escape protection.  On success
 * *out_resolved_path (when not NULL) receives a malloc'd host path suitable
 * for resolving that file's own backing reference; the caller frees it. */
img_status path_policy_open_relative_readonly(
    const char* base_image_path,
    const uint8_t* name,
    size_t name_length,
    FILE** out_stream,
    path_identity* out_identity,
    char** out_resolved_path);

/* Open a trusted host path (for internal callers only) read-only, requiring a
 * regular file. */
img_status path_policy_open_readonly(
    const char* host_path,
    FILE** out_stream,
    path_identity* out_identity);

/* Identify an already opened stream's underlying regular file. */
img_status path_policy_stream_identity(
    FILE* stream,
    path_identity* out_identity);

int path_policy_identity_equal(
    const path_identity* left,
    const path_identity* right);

#endif
