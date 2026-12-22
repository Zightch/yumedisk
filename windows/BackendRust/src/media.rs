//! The storage backend boundary.

use crate::error::BackendError;

/// A random-access logical block device supplied by the host.
///
/// The media object is owned by the disk from creation to removal. Pointer
/// returning methods must keep the returned address stable for the whole disk
/// lifetime.
pub trait Media: Send + Sync + 'static {
    /// Total media capacity in bytes.
    fn size_bytes(&self) -> u64;

    /// Read `buffer.len()` bytes starting at `offset`.
    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError>;

    /// Write `data` at `offset`. Returning `Ok(())` means the media accepted the write.
    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError>;

    /// Read-direct address, or `None` to use `read_locked`.
    fn source_ptr(&self, _offset: u64, _length: usize) -> Option<*const u8> {
        None
    }

    /// Write-direct address, or `None` to use `stage_write`.
    fn target_ptr(&self, _offset: u64, _length: usize) -> Option<*mut u8> {
        None
    }

    /// Whether the media currently holds unwritten cached data.
    fn cache_busy(&self) -> bool {
        false
    }

    /// Drop pending media data on explicit discard teardown.
    fn discard_pending(&self) {}

    /// Adopt acknowledged-but-uncommitted staged records during safe eject.
    ///
    /// The default implementation writes the records in the given order.
    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        let count = writes.len();
        for (offset, data) in writes {
            self.write_locked(offset, &data)?;
        }
        Ok(count)
    }

    /// Number of adopted records that have not reached the backend yet.
    fn adopted_count(&self) -> usize {
        0
    }

    /// A non-zero section handle selects page delivery for this disk.
    fn media_section_handle(&self) -> Option<u64> {
        None
    }
}
