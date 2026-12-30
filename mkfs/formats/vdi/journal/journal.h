#ifndef VDI_JOURNAL_H
#define VDI_JOURNAL_H

#ifdef __cplusplus
extern "C" {
#endif

#include "../host.h"
#include <img/img_status.h>

#include <stdint.h>

/*
 * Crash-safe transaction journal for operations that move block data in
 * place (compact / discard).  The journal is appended after the current end
 * of the image file, so it never overlaps the block map or the data region:
 *
 *   [ pre header | header | block map | data region ][ journal ]
 *
 * Journal layout, all integers little endian and every section started on a
 * 512 byte boundary:
 *
 *   journal header (512 bytes)
 *   original block map   (block_map_padded_bytes)
 *   target block map     (block_map_padded_bytes)
 *   move records         (move_count * 32 bytes, padded to 512)
 *   staged block copies  (move_count * align(total_block_span, 512))
 *   journal trailer      (512 bytes)
 *   apply marker         (512 bytes, version 2 only)
 *   journal start marker (512 bytes, version 2 only)
 *
 * The header and the trailer both carry a CRC32 over every byte of the
 * journal except the trailing trailer, with the CRC field of the journal
 * header treated as zero.  A journal is only considered committed when the
 * whole record validates; an invalid journal record must make the caller
 * refuse to open the image instead of guessing.  A marker whose magic matches
 * but whose fields or CRC do not is an uncommitted half write, not a complete
 * record, and is handled by the marker states below.
 *
 * Version 2 writes the start marker first and flushes it; it records where
 * the journal begins so recovery can find the journal even if the trailer
 * never landed.  The apply marker is written and flushed after the journal
 * is durable but before any block is moved.  Each marker is one 512 byte
 * write, so recovery distinguishes three states per marker:
 *   - absent (the slot is still all zero, or its non-zero content is not a
 *     prefix of the marker magic): the marker was never written; non-prefix
 *     content is foreign garbage, not a torn marker, and recovery never
 *     truncates because of it;
 *   - valid (magic, fields and CRC all match): the marker is committed and
 *     its recorded journal_start / total_length are authoritative;
 *   - partial (the slot holds a non-empty prefix of the magic followed by all
 *     zeros, or the magic matches but fields or CRC do not): the one-block
 *     write was interrupted before it committed, so the marker is treated as
 *     uncommitted.
 *
 * The partial state covers a torn write inside the magic itself: the marker
 * slot is zero when first used, so an interrupted 512 byte write can leave
 * only a leading prefix of the magic followed by zeros.  The recovery path
 * treats a partial start marker as an uncommitted extension and truncates to
 * the block map extent, and a partial apply marker as "apply never started"
 * and truncates to journal_start without replaying.
 *
 * The data region ends at the highest block map entry, not at
 * blocks_allocated: the block map may be sparse, so max_entry + 1 can exceed
 * the number of allocated blocks.  That extent is computed by the same
 * routine as layout validation.  Recovery therefore distinguishes:
 *   - valid start marker with valid apply marker: replay the journal (roll
 *     forward), which is idempotent;
 *   - valid start marker without a valid apply marker (absent, or a
 *     recognizable partial marker): the data region was not modified, so
 *     validate the journal and truncate the tail back to journal_start; an
 *     apply slot that is neither empty nor a recognizable marker refuses to
 *     open instead;
 *   - partial start marker: the journal header was never written, so truncate
 *     the uncommitted extension back to the block map extent;
 *   - no marker and no trailer, with every byte past the block map extent
 *     still zero: the tail extension was persisted before the start marker,
 *     so it is an uncommitted extension and is truncated back to that extent;
 *   - invalid journal header / trailer, or a complete journal whose CRC does
 *     not validate: refuse to open.
 * Version 1 journals predate both markers and are always replayed.
 *
 * Every staged block copy is keyed by the destination entry it belongs to
 * and is read from the original location that held that content before the
 * transaction started (move chains are flattened by the planner), so replay
 * is idempotent and order independent.
 */

#define VDI_JOURNAL_HEADER_SIZE UINT32_C(512)
#define VDI_JOURNAL_TRAILER_SIZE UINT32_C(512)
#define VDI_JOURNAL_VERSION UINT32_C(2)
#define VDI_JOURNAL_VERSION_LEGACY UINT32_C(1)
#define VDI_JOURNAL_MOVE_RECORD_SIZE UINT32_C(32)

/* Version 2 marker block layout.  Both markers have the same 512 byte shape;
 * only the magic differs. */
#define VDI_JOURNAL_MARKER_SIZE UINT32_C(512)
#define VDI_JOURNAL_MARKER_OFFSET_MAGIC 0U
#define VDI_JOURNAL_MARKER_OFFSET_VERSION 8U
#define VDI_JOURNAL_MARKER_OFFSET_MARKER_SIZE 12U
#define VDI_JOURNAL_MARKER_OFFSET_JOURNAL_START 16U
#define VDI_JOURNAL_MARKER_OFFSET_TOTAL_LENGTH 24U
#define VDI_JOURNAL_MARKER_OFFSET_CRC32 32U
#define VDI_JOURNAL_MARKER_CRC_BYTES 32U
#define VDI_JOURNAL_MARKER_TAIL_SIZE \
    ((uint64_t)VDI_JOURNAL_MARKER_SIZE * 2U)

typedef struct vdi_move_record {
    uint32_t dst_entry;
    uint32_t src_entry;
    uint32_t src_origin_entry;
    uint32_t reserved;
    uint64_t data_offset;
    uint64_t data_length;
} vdi_move_record;

typedef struct vdi_transaction_plan {
    uint32_t* target_block_map;
    uint32_t* origin_entries;
    /* Per logical block: entry that still holds its pre-transaction content.
     * Moves only copy data, so this stays valid while the plan is simulated. */
    uint32_t* logical_origin_entries;
    vdi_move_record* moves;
    uint32_t move_count;
    uint32_t move_capacity;
    uint32_t blocks_in_image;
    uint32_t target_blocks_allocated;
    uint32_t total_block_span;
    unsigned char target_uuid_modify[16];
    uint64_t journal_start;
    uint64_t journal_length;
    uint64_t final_host_size;
    int journal_written;
} vdi_transaction_plan;

struct vdi_file_context;

img_status vdi_plan_init(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan);
void vdi_plan_free(vdi_transaction_plan* plan);
img_status vdi_plan_discard_block(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map,
    uint32_t logical_block_index);
/* Release an allocated logical block and set its entry to replacement_entry
 * (VDI_BLOCK_ZERO or VDI_BLOCK_FREE).  Unallocated entries are left alone. */
img_status vdi_plan_release_block(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map,
    uint32_t logical_block_index,
    uint32_t replacement_entry);
img_status vdi_plan_pack_allocated_entries(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map);

/* Journal the plan, make it durable and then record the apply marker.  No
 * block may move before this succeeds; on success plan->journal_written is
 * set. */
img_status vdi_transaction_begin(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan);
/* Execute the planned moves (order follows the planner).  Callers set
 * context->recovery_required when this or a later step fails. */
img_status vdi_transaction_apply_moves(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan);
/* Journal the plan and execute the planned moves.  Sets
 * context->recovery_required when the failure leaves the journal on disk. */
img_status vdi_transaction_execute(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan);
/* Publish the target block map and header, flush, clear the journal and
 * shrink the host file to its final size. */
img_status vdi_transaction_commit(
    struct vdi_file_context* context,
    vdi_transaction_plan* plan);

/* Called on open before the block map is loaded.  Returns OK when no journal
 * is present or after a valid journal has been replayed and cleared.  Marker
 * blocks whose magic matches but whose fields or CRC do not are half-written
 * and uncommitted, so they are rolled back instead of rejected.  An
 * unreadable or inconsistent journal record yields IMG_STATUS_LAYOUT_ERROR
 * and the image is left untouched. */
img_status vdi_recover_journal(
    vdi_host* host,
    struct vdi_file_context* context,
    int apply,
    int* repair_needed_out);

#ifdef __cplusplus
}
#endif

#endif
