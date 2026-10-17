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

    fn cache_busy(&self) -> bool {
        false
    }
}
