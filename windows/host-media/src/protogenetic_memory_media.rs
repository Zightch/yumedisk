use backend_rust::BackendError;
use backend_rust::Media;

use crate::DenseMemoryMedia;
use crate::DenseMemoryMediaError;

/// Dense memory disk with the locked-read/locked-write interface only.
///
/// The bytes live in the same shared section as [`DenseMemoryMedia`], but this
/// media deliberately does not expose `source_ptr`, `target_ptr` or
/// `shared_memory_handle`. AppKernel therefore copies every read and write
/// through `read_locked` / `write_locked`, matching the raw-file media path.
/// It exists to measure that copy path without a real file behind it.
#[derive(Debug, Clone)]
pub struct ProtogeneticMemoryMedia {
    inner: DenseMemoryMedia,
}

impl ProtogeneticMemoryMedia {
    pub fn new(size_bytes: u64) -> Result<Self, DenseMemoryMediaError> {
        Ok(Self {
            inner: DenseMemoryMedia::new(size_bytes)?,
        })
    }
}

impl Media for ProtogeneticMemoryMedia {
    fn size_bytes(&self) -> u64 {
        self.inner.size_bytes()
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        self.inner.read_locked(offset, buffer)
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        self.inner.write_locked(offset, data)
    }
}

#[cfg(test)]
mod tests {
    use super::ProtogeneticMemoryMedia;
    use backend_rust::Media;

    #[test]
    fn locked_media_round_trips_through_read_and_write_locked() {
        let media = ProtogeneticMemoryMedia::new(8192).expect("media should be created");
        let payload = vec![0x5Au8; 4096];

        media
            .write_locked(4096, &payload)
            .expect("write should succeed");
        let mut readback = vec![0u8; payload.len()];
        media
            .read_locked(4096, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, payload);
    }

    #[test]
    fn locked_media_exposes_no_direct_pointer_path() {
        let media = ProtogeneticMemoryMedia::new(4096).expect("media should be created");

        assert!(media.source_ptr(0, 4096).is_none());
        assert!(media.target_ptr(0, 4096).is_none());
        assert!(media.shared_memory_handle().is_none());
    }
}
