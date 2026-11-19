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
    fn shared_memory_handle(&self) -> Option<u64> {
        None
    }
}
