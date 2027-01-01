#ifndef YUMEDISK_API_H
#define YUMEDISK_API_H

#include <img/img_instance.h>
#include <img/img_plugin.h>
#include <img/img_status.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEFAULT_CLUSTER_SIZE 65536u
#define MIN_CLUSTER_SIZE 512u
#define MAX_CLUSTER_SIZE (2u * 1024u * 1024u)

/*
 * Internal QCOW2 plugin options.  This header is not part of the public
 * mkfs/include/img SDK; it only exists for plugin tests and later phases.
 * cluster_size == 0 selects DEFAULT_CLUSTER_SIZE.
 *
 * For creation, backing_file/backing_format/backing_path are optional internal
 * overlay options.  The public plugin entry always passes no options and keeps
 * creating standalone images.
 *   - backing_file is the relative name stored in the overlay header; it is
 *     validated with the strict relative-path policy rooted at the new image's
 *     directory.
 *   - backing_format must be "raw" or "qcow2"; the parent is opened read-only
 *     and validated before the overlay is published.  Missing/unknown formats
 *     are never probed from file contents.
 *   - backing_path is an optional trusted host path (for internal callers)
 *     that must identify the same regular file as backing_file resolves to.
 *     When backing_file is NULL, its basename is used as the stored name.
 * Open options are ignored when an existing valid image is opened.
 */
typedef struct open_options {
    uint32_t struct_size;
    uint32_t cluster_size;
    const char* backing_file;
    const char* backing_format;
    const char* backing_path;
} open_options;

img_status open_with_options(
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    const open_options* options,
    img_instance* out_io);

img_status open_with_options_result(
    const char* path,
    uint32_t open_flags,
    uint32_t sector_size,
    uint64_t create_size_bytes,
    const open_options* options,
    img_instance* out_io,
    img_open_result* out_result);

/*
 * Internal range discard for v3 images (not part of the public img_instance ABI).
 * offset must be cluster aligned.  length must be cluster aligned, except that
 * a range ending exactly at io->size_bytes may cover a final partial cluster
 * (QEMU-style tail exception).  Fully covered clusters become zero-plain
 * clusters (or stay unallocated when the image has no backing file) and their
 * old host clusters are released from the refcount.  On a backed overlay the
 * zero-plain descriptor also masks the backing file.  Out-of-range arguments
 * return INVALID_ARGUMENT, unaligned/unsupported requests and read-only images
 * return UNSUPPORTED.
 */
img_status discard_range(img_instance* io, uint64_t offset, uint64_t length);

#ifdef __cplusplus
}
#endif

#endif
