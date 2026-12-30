#ifndef YUMEDISK_VALIDATE_H
#define YUMEDISK_VALIDATE_H

#include "geometry.h"
#include "header.h"

#include <img/img_status.h>

#include <stdint.h>
#include <stdio.h>

typedef enum validate_repair_mode {
    /* Reject every refcount mismatch or leak (default open path). */
    VALIDATE_REPAIR_STRICT = 0,
    /* Repair clusters whose refcount is higher than the number of
     * references (leaks and over-counts), equivalent to
     * `qemu-img check -r leaks`.  Structural errors and under-counts are
     * still rejected without writing. */
    VALIDATE_REPAIR_LEAKS = 1,
    /* Read-only SAFE_REPAIR: validate fully, but return UNSUPPORTED
     * without writing when leak repair would be required. */
    VALIDATE_REPAIR_CHECK_ONLY = 2
} validate_repair_mode;

/*
 * Validate a QCOW2 v3 standalone image in the phase 1 profile.
 * On success, *out_table_entries receives the decoded refcount table entries
 * (host byte offsets of refcount blocks, zero when unallocated) and
 * *out_table_capacity its entry count.  The caller owns the array.
 * repair_mode selects strict validation or the bounded leak repair above.
 */
img_status validate_image(
    FILE* stream,
    uint64_t file_size,
    const image_header* header,
    const cluster_geometry* geometry,
    uint32_t repair_mode,
    uint64_t** out_table_entries,
    uint64_t* out_table_capacity,
    int* repair_needed_out);

#endif
