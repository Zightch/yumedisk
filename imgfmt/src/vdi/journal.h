#ifndef IMGFMT_VDI_JOURNAL_H
#define IMGFMT_VDI_JOURNAL_H

#include <img/img_io.h>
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
 * whole record validates; an invalid journal must make the caller refuse to
 * open the image instead of guessing.
 *
 * Version 2 writes the start marker first and flushes it; it records where
 * the journal begins so recovery can find the journal even if the trailer
 * never landed.  The apply marker is written and flushed after the journal
 * is durable but before any block is moved.  Recovery therefore distinguishes:
 *   - start marker with no valid trailer or apply marker: the data region was
 *     not modified, so truncate the tail back to journal_start;
 *   - start marker and apply marker: replay the journal (roll forward), which
 *     is idempotent;
 *   - no marker and no trailer, with every byte past the pre-transaction end
 *     still zero: the tail extension was persisted before the start marker,
 *     so it is an uncommitted extension and is truncated back to the length
 *     the on-disk header describes;
 *   - invalid header / CRC: refuse to open.
 * Version 1 journals predate both markers and are always replayed.
 *
 * Every staged block copy is keyed by the destination entry it belongs to
 * and is read from the original location that held that content before the
 * transaction started (move chains are flattened by the planner), so replay
 * is idempotent and order independent.
 */

#define IMGFMT_VDI_JOURNAL_HEADER_SIZE UINT32_C(512)
#define IMGFMT_VDI_JOURNAL_TRAILER_SIZE UINT32_C(512)
#define IMGFMT_VDI_JOURNAL_VERSION UINT32_C(2)
#define IMGFMT_VDI_JOURNAL_VERSION_LEGACY UINT32_C(1)
#define IMGFMT_VDI_JOURNAL_MOVE_RECORD_SIZE UINT32_C(32)

typedef struct imgfmt_vdi_move_record {
    uint32_t dst_entry;
    uint32_t src_entry;
    uint32_t src_origin_entry;
    uint32_t reserved;
    uint64_t data_offset;
    uint64_t data_length;
} imgfmt_vdi_move_record;

typedef struct imgfmt_vdi_transaction_plan {
    uint32_t* target_block_map;
    uint32_t* origin_entries;
    /* Per logical block: entry that still holds its pre-transaction content.
     * Moves only copy data, so this stays valid while the plan is simulated. */
    uint32_t* logical_origin_entries;
    imgfmt_vdi_move_record* moves;
    uint32_t move_count;
    uint32_t move_capacity;
    uint32_t blocks_in_image;
    uint32_t target_blocks_allocated;
    uint32_t total_block_span;
    unsigned char target_uuid_last_snap[16];
    uint64_t journal_start;
    uint64_t journal_length;
    uint64_t final_host_size;
    int journal_written;
} imgfmt_vdi_transaction_plan;

struct imgfmt_vdi_file_context;

img_status imgfmt_vdi_plan_init(
    struct imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan);
void imgfmt_vdi_plan_free(imgfmt_vdi_transaction_plan* plan);
img_status imgfmt_vdi_plan_discard_block(
    struct imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan,
    uint32_t* reverse_block_map,
    uint32_t logical_block_index);
img_status imgfmt_vdi_plan_pack_allocated_entries(
    struct imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan,
    uint32_t* reverse_block_map);

/* Journal the plan, make it durable and then record the apply marker.  No
 * block may move before this succeeds; on success plan->journal_written is
 * set. */
img_status imgfmt_vdi_transaction_begin(
    struct imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan);
/* Execute the planned moves (order follows the planner).  Callers set
 * context->recovery_required when this or a later step fails. */
img_status imgfmt_vdi_transaction_apply_moves(
    struct imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan);
/* Publish the target block map and header, flush, clear the journal and
 * shrink the host file to its final size. */
img_status imgfmt_vdi_transaction_commit(
    struct imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan);

/* Called on open before the block map is loaded.  Returns OK when no journal
 * is present or after a valid journal has been replayed and cleared.  An
 * unreadable or inconsistent journal yields IMG_STATUS_LAYOUT_ERROR and the
 * image is left untouched. */
img_status imgfmt_vdi_recover_journal(
    img_io* host_io,
    struct imgfmt_vdi_file_context* context);

#endif
