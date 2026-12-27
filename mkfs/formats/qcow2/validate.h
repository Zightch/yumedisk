#ifndef YUMEDISK_VALIDATE_H
#define YUMEDISK_VALIDATE_H

#include "geometry.h"
#include "header.h"

#include <img/img_status.h>

#include <stdint.h>
#include <stdio.h>

/*
 * Strictly validate a QCOW2 v3 standalone image in the phase 1 profile.
 * On success, *out_table_entries receives the decoded refcount table entries
 * (host byte offsets of refcount blocks, zero when unallocated) and
 * *out_table_capacity its entry count.  The caller owns the array.
 */
img_status validate_image(
    FILE* stream,
    uint64_t file_size,
    const image_header* header,
    const cluster_geometry* geometry,
    uint64_t** out_table_entries,
    uint64_t* out_table_capacity);

#endif
