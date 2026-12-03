use std::sync::Arc;

use crate::error::BackendError;

pub trait Media: Send + Sync + 'static {
    fn size_bytes(&self) -> u64;

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError>;

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError>;

    /// Pointer to `length` bytes at `offset` that stays valid and unchanged
    /// while the caller holds a read lease (see `read_source` in the disk
    /// operations). `None` means this media cannot expose its buffer and reads
    /// have to be copied. Implementations must not move the buffer afterwards.
    fn source_ptr(&self, _offset: u64, _length: usize) -> Option<*const u8> {
        None
    }

    /// Writable counterpart of `source_ptr`: the address the miniport copies a
    /// write payload into while it settles that write's ack. `None` means the
    /// bytes have to travel through `stage_write` and the deferred commit.
    /// Implementations must return a pointer that stays valid and unmoved for
    /// the whole life of the disk; the caller keeps read leases off the range
    /// until the copy is done.
    fn target_ptr(&self, _offset: u64, _length: usize) -> Option<*mut u8> {
        None
    }

    fn cache_busy(&self) -> bool {
        false
    }

    /// Give up on data that the app already acknowledged but that has not
    /// reached the backing store yet.  Called before the media is dropped on
    /// a forced eject: the caller has told the user that the app-side cache
    /// is discarded, so `Drop` must not wait for any pending commit.
    fn discard_pending(&self) {}

    /// Take ownership of staged records that the application already
    /// acknowledged. Called on the system-eject path: the record bytes must
    /// live somewhere the media will still flush, because the disk runtime is
    /// about to be torn down. The default writes them in order; network media
    /// queue them for its own worker and return immediately.
    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        let count = writes.len();
        for (offset, data) in writes {
            self.write_locked(offset, &data)?;
        }
        Ok(count)
    }

    /// Number of adopted records that have not reached the backing store yet.
    /// Independent from `cache_busy`: one is the media cache's own dirty set,
    /// the other is this adoption buffer.
    fn adopted_count(&self) -> usize {
        0
    }

    /// Handle of a section whose pages hold this media, when the miniport can
    /// map the same pages and serve read and write SRBs directly. `None` keeps
    /// the disk on the batch queue. Implementations must keep the section
    /// alive for the life of the media.
    fn media_section_handle(&self) -> Option<u64> {
        None
    }
}

/// Whether `media.target_ptr` can hand the miniport writable media memory.
///
/// The host uses this once per disk to decide whether a locked read
/// (`read_locked`) has to take a `media_readers` lease: for a media that never
/// exposes a writable address a direct write cannot exist, so the read must not
/// sit in that handshake (a network read would otherwise block commits for its
/// whole round trip). Every implementation in this repository decides
/// capability for the whole device, so probing the first byte answers for all
/// ranges. The returned pointer is only inspected, never dereferenced.
pub(crate) fn exposes_direct_write_target(media: &dyn Media) -> bool {
    media.target_ptr(0, 1).is_some()
}

/// Transparent `Media` wrapper used only at the boxed ownership boundary. The
/// runtime keeps the instance as `Arc<dyn Media>` so a read can copy the handle
/// and call into the media after the runtime lock is released; the create
/// failure path and `remove_managed_disk_with_media` still hand the instance
/// back to their callers as `Box<dyn Media>`. Boxing this wrapper keeps that
/// public shape without giving up the shared ownership: the box owns the
/// wrapper, and dropping it only drops that one `Arc` reference.
pub(crate) struct SharedMedia(pub(crate) Arc<dyn Media>);

impl Media for SharedMedia {
    fn size_bytes(&self) -> u64 {
        self.0.size_bytes()
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        self.0.read_locked(offset, buffer)
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        self.0.write_locked(offset, data)
    }

    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        self.0.source_ptr(offset, length)
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        self.0.target_ptr(offset, length)
    }

    fn cache_busy(&self) -> bool {
        self.0.cache_busy()
    }

    fn discard_pending(&self) {
        self.0.discard_pending()
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        self.0.adopt_pending(writes)
    }

    fn adopted_count(&self) -> usize {
        self.0.adopted_count()
    }

    fn media_section_handle(&self) -> Option<u64> {
        self.0.media_section_handle()
    }
}
