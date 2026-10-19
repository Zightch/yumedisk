use std::sync::Arc;
use std::sync::RwLock;

use backend_rust::BackendError;
use backend_rust::Media;

#[derive(Debug, Clone)]
pub struct DenseMem {
    bytes: Arc<RwLock<Vec<u8>>>,
}

impl DenseMem {
    pub fn new(size_bytes: u64) -> Result<Self, BackendError> {
        let size = usize::try_from(size_bytes).map_err(|_| BackendError::InvalidDiskSizeBytes)?;
        Ok(Self {
            bytes: Arc::new(RwLock::new(vec![0; size])),
        })
    }
}

impl Media for DenseMem {
    fn size_bytes(&self) -> u64 {
        self.bytes.read().expect("dense mem poisoned").len() as u64
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        let bytes = self.bytes.read().expect("dense mem poisoned");
        let begin = usize::try_from(offset).map_err(|_| BackendError::InvalidParameter)?;
        let end = begin
            .checked_add(buffer.len())
            .ok_or(BackendError::InvalidParameter)?;
        if end > bytes.len() {
            return Err(BackendError::InvalidParameter);
        }
        buffer.copy_from_slice(&bytes[begin..end]);
        Ok(())
    }

    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        let bytes = self.bytes.read().expect("dense mem poisoned");
        let begin = usize::try_from(offset).ok()?;
        let end = begin.checked_add(length)?;
        if end > bytes.len() {
            return None;
        }
        // The Vec never reallocates: denseMem is sized once at creation and only
        // ever written in place, and the caller holds a lease that keeps commits
        // out for as long as it reads through this pointer.
        Some(bytes[begin..].as_ptr())
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        let bytes = self.bytes.read().expect("dense mem poisoned");
        let begin = usize::try_from(offset).ok()?;
        let end = begin.checked_add(length)?;
        if end > bytes.len() {
            return None;
        }
        // Same contract as `source_ptr`: the Vec is sized once and never
        // reallocated, and the caller keeps read leases off this range until
        // the miniport's copy is done.
        Some(bytes[begin..].as_ptr() as *mut u8)
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        let mut bytes = self.bytes.write().expect("dense mem poisoned");
        let begin = usize::try_from(offset).map_err(|_| BackendError::InvalidParameter)?;
        let end = begin
            .checked_add(data.len())
            .ok_or(BackendError::InvalidParameter)?;
        if end > bytes.len() {
            return Err(BackendError::InvalidParameter);
        }
        bytes[begin..end].copy_from_slice(data);
        Ok(())
    }
}
