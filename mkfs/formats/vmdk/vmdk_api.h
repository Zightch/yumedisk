#ifndef YUMEDISK_MKFS_FORMATS_VMDK_API_H
#define YUMEDISK_MKFS_FORMATS_VMDK_API_H

#ifdef __cplusplus
extern "C" {
#endif

#include <img/img_instance.h>
#include <img/img_status.h>

#include <stdint.h>

/* Format-specific inspection interface used by plugin tests and future
 * internal VMDK extensions.  It is not part of the public img SDK. */
typedef struct vmdk_file_info {
    char create_type[64];
    uint64_t size_bytes;
    uint64_t capacity_sectors;
    uint32_t grain_size_sectors;
    uint32_t num_gtes_per_gt;
    uint32_t sparse_version;
    uint32_t sparse_flags;
    uint32_t cid;
    uint32_t parent_cid;
    uint64_t descriptor_offset_sectors;
    uint64_t descriptor_size_sectors;
    uint64_t rgd_offset_sectors;
    uint64_t gd_offset_sectors;
    uint64_t grain_offset_sectors;
    uint64_t grain_count;
    uint64_t gt_count;
    uint64_t allocated_grains;
    uint64_t host_size_bytes;
    uint32_t extent_count;
} vmdk_file_info;

/* Internal subformat selectors for vmdk_open_with_options().  The public
 * plugin entry always creates VMDK_SUBFORMAT_MONOLITHIC_SPARSE. */
enum {
    VMDK_SUBFORMAT_MONOLITHIC_SPARSE = 0U,
    VMDK_SUBFORMAT_MONOLITHIC_FLAT = 1U,
    VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE = 2U,
    VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT = 3U
};

/* Parent link style used when creating a child image via
 * VMDK_PARENT_LINK_QEMU_VMWARE (default): parentCID equals the parent's CID
 * and parentFileNameHint holds the path relative to the descriptor directory;
 * DDB UUID parent fields are populated when the parent has them.
 * VMDK_PARENT_LINK_VIRTUALBOX: parentCID=ffffffff, no parentFileNameHint, and
 * the parent is matched at open time by DDB UUID in the same directory. */
enum {
    VMDK_PARENT_LINK_QEMU_VMWARE = 0U,
    VMDK_PARENT_LINK_VIRTUALBOX = 1U
};

typedef struct vmdk_open_options {
    uint32_t subformat;
    uint32_t sector_size;
    uint64_t create_size_bytes;
    /* Internal test override; 0 selects the VMDK standard 2047 MiB split. */
    uint64_t split_size_bytes;
    /* Creation-only option: nonzero creates SPARSE extents with sparse header
     * version 2 and flags bit2 (zeroed-grain, GTE=1).  Default 0 keeps the
     * version 1 / flags 0x3 layout that VirtualBox 7.2 accepts.  Only valid
     * for the sparse subformats. */
    uint32_t zeroed_grain;
    /* Internal child creation: when create_parent_path is non-NULL and
     * non-empty, create a child of that parent (opened read-only).  A zero
     * create_size_bytes inherits the parent capacity.  Only monolithicSparse
     * child creation is supported.  The parent path is trusted internal
     * input; the generated descriptor only stores a relative hint that stays
     * inside the child directory tree. */
    const char* create_parent_path;
    uint32_t create_parent_link_type;
} vmdk_open_options;

/* Opens an existing image of any supported subformat (auto-detected).  For
 * creation, options selects the subformat, capacity, sector size and optional
 * split size.  Passing NULL selects the public defaults. */
img_status vmdk_open_with_options(
    const char* path,
    uint32_t open_flags,
    const vmdk_open_options* options,
    img_instance* out_io);

img_status vmdk_file_get_info(img_instance* io, vmdk_file_info* info);

/* Internal full metadata check / safe repair interface.  flags == 0 only
 * checks (any corruption or inconsistency returns LAYOUT_ERROR); with
 * VMDK_REPAIR_SAFE, a provably single-copy damaged redundant/primary GD or
 * single-copy damaged GT is restored from the other valid copy.  Images whose
 * two copies are both valid but differ, or whose descriptor/parent/capacity
 * is invalid, are never guessed at and fail with LAYOUT_ERROR.  Repairs are
 * flushed before success is returned and only touch this image's own files
 * (parent chains stay read-only).  A read-only image that needs repair
 * returns UNSUPPORTED without modifying the file. */
enum {
    VMDK_REPAIR_SAFE = 1u << 0
};

typedef struct vmdk_repair_result {
    uint32_t checked_extents;
    uint32_t repaired_gd_copies;
    uint32_t repaired_gt_copies;
    uint64_t allocated_grains;
} vmdk_repair_result;

img_status vmdk_file_check_and_repair(
    img_instance* io,
    uint32_t flags,
    vmdk_repair_result* result);

/* Internal discard for sparse images (base or child).  Only images whose
 * extents are all SPARSE are supported; monolithicFlat, split FLAT and other
 * non-sparse subformats return UNSUPPORTED.  A read-only image returns
 * UNSUPPORTED.  offset/length are byte-granular and must lie within
 * [0, size_bytes]; an out-of-range request returns INVALID_ARGUMENT.  On a
 * base image a fully discarded grain is released to GTE=0 (unallocated) and
 * an unallocated or explicit-zero range stays zero without allocation; on a
 * child image a fully discarded grain reads zero and never falls back to the
 * parent (GTE=1 when zeroed_grain is enabled, otherwise an allocated zero
 * grain), and a partial discard of an unallocated grain first copies the
 * parent grain.  Parent chains stay read-only.  fill_range(value=0) keeps its
 * normal write-zero/COW semantics and is not equivalent to discard. */
img_status vmdk_file_discard_range(
    img_instance* io,
    uint64_t offset,
    uint64_t length);

/* Result of vmdk_file_compact(). */
typedef struct vmdk_compact_result {
    uint64_t old_size_bytes;
    uint64_t new_size_bytes;
    uint64_t old_allocated_grains;
    uint64_t new_allocated_grains;
    uint64_t released_grains;
} vmdk_compact_result;

/* Internal space-reclaiming compact for monolithicSparse base and child
 * images.  Only monolithicSparse is supported; flat/split/stream and other
 * subformats return UNSUPPORTED, as does a read-only image.  The image is
 * rebuilt into a temporary file in the same directory (all-zero allocated
 * grains are released; on a child, grains equal to the parent are released
 * to GTE=0 and all-zero grains become GTE=1 only when zeroed_grain is
 * enabled), flushed, and then replaces the original path.  The descriptor,
 * CID, parent chain, capacity and logical content are preserved; the parent
 * image is never modified.  Any failure leaves the original image intact and
 * removes the temporary file.  result may be NULL. */
img_status vmdk_file_compact(
    img_instance* io,
    vmdk_compact_result* result);

#ifdef __cplusplus
}
#endif

#endif
