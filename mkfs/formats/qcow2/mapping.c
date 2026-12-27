#include "mapping.h"

#include <stddef.h>

img_status l1_decode(uint64_t raw, int* has_l2, uint64_t* l2_offset, int* copied)
{
    uint64_t offset;
    int is_copied;

    if ((raw & L1_RESERVED_MASK) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    offset = raw & L1_OFFSET_MASK;
    is_copied = ((raw & L2_FLAG_COPIED) != 0U) ? 1 : 0;
    if ((offset == 0U) && (is_copied != 0)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (has_l2 != NULL) {
        *has_l2 = (offset != 0U) ? 1 : 0;
    }
    if (l2_offset != NULL) {
        *l2_offset = offset;
    }
    if (copied != NULL) {
        *copied = is_copied;
    }
    return IMG_STATUS_OK;
}

img_status l2_decode(uint64_t raw, l2_entry* out_entry)
{
    uint64_t offset;
    int copied;

    if (out_entry == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((raw & L2_FLAG_COMPRESSED) != 0U) {
        if ((raw & L2_FLAG_COPIED) != 0U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        out_entry->kind = L2_COMPRESSED;
        out_entry->host_offset = 0U;
        out_entry->copied = 0;
        return IMG_STATUS_OK;
    }
    if ((raw & L2_STD_RESERVED_MASK) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    offset = raw & L2_OFFSET_MASK;
    copied = ((raw & L2_FLAG_COPIED) != 0U) ? 1 : 0;
    if ((raw & L2_FLAG_ZERO) != 0U) {
        if ((offset == 0U) && (copied != 0)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        out_entry->kind = L2_ZERO;
        out_entry->host_offset = offset;
        out_entry->copied = copied;
        return IMG_STATUS_OK;
    }
    if (offset == 0U) {
        if (copied != 0) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        out_entry->kind = L2_UNALLOCATED;
        out_entry->host_offset = 0U;
        out_entry->copied = 0;
        return IMG_STATUS_OK;
    }
    out_entry->kind = L2_NORMAL;
    out_entry->host_offset = offset;
    out_entry->copied = copied;
    return IMG_STATUS_OK;
}

img_status l2_decode_supported(uint64_t raw, l2_entry* out_entry)
{
    img_status status = l2_decode(raw, out_entry);

    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (out_entry->kind == L2_COMPRESSED) {
        return IMG_STATUS_UNSUPPORTED;
    }
    return IMG_STATUS_OK;
}

int l2_entry_owns_cluster(const l2_entry* entry)
{
    if (entry == NULL) {
        return 0;
    }
    return (entry->kind == L2_NORMAL) ||
           ((entry->kind == L2_ZERO) && (entry->host_offset != 0U));
}

static uint64_t apply_copied_flag(uint64_t raw, int copied)
{
    return (copied != 0) ? (raw | L2_FLAG_COPIED) : raw;
}

uint64_t l1_encode(uint64_t l2_offset, int copied)
{
    return apply_copied_flag(l2_offset & L1_OFFSET_MASK, copied);
}

uint64_t l2_encode_normal(uint64_t data_offset, int copied)
{
    return apply_copied_flag(data_offset & L2_OFFSET_MASK, copied);
}

uint64_t l2_encode_zero(uint64_t data_offset, int copied)
{
    uint64_t raw = (data_offset & L2_OFFSET_MASK) | L2_FLAG_ZERO;

    /* bit 63 without a host cluster is an invalid zero-plain descriptor. */
    if ((copied != 0) && ((raw & L2_OFFSET_MASK) != 0U)) {
        raw |= L2_FLAG_COPIED;
    }
    return raw;
}
