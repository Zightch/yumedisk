use std::sync::Arc;
use std::sync::RwLock;

use backend_rust::BackendError;
use backend_rust::Media;
use backend_rust::SharedMemory;

#[derive(Debug, Clone)]
pub struct DenseMem {
    bytes: Arc<RwLock<SharedMemory>>,
}

impl DenseMem {
    pub fn new(size_bytes: u64) -> Result<Self, BackendError> {
        let memory =
            SharedMemory::new(size_bytes).map_err(|_| BackendError::InvalidDiskSizeBytes)?;
        Ok(Self {
            bytes: Arc::new(RwLock::new(memory)),
        })
    }

    fn range(&self, offset: u64, length: usize) -> Result<usize, BackendError> {
        let memory = self.bytes.read().expect("dense mem poisoned");
        let begin = usize::try_from(offset).map_err(|_| BackendError::InvalidParameter)?;
        let end = begin
            .checked_add(length)
            .ok_or(BackendError::InvalidParameter)?;
        if end > memory.len() {
            return Err(BackendError::InvalidParameter);
        }
        Ok(begin)
    }
}

impl Media for DenseMem {
    fn size_bytes(&self) -> u64 {
        self.bytes.read().expect("dense mem poisoned").len() as u64
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        let begin = self.range(offset, buffer.len())?;
        let memory = self.bytes.read().expect("dense mem poisoned");
        unsafe {
            std::ptr::copy_nonoverlapping(
                memory.as_ptr().add(begin),
                buffer.as_mut_ptr(),
                buffer.len(),
            );
        }
        Ok(())
    }

    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        let begin = self.range(offset, length).ok()?;
        let memory = self.bytes.read().expect("dense mem poisoned");
        // The mapping address never changes; the caller holds a read lease
        // that keeps commits out for as long as it reads through this pointer.
        Some(unsafe { memory.as_ptr().add(begin) })
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        let begin = self.range(offset, length).ok()?;
        let memory = self.bytes.read().expect("dense mem poisoned");
        // Same contract as `source_ptr`: the miniport copies a write payload
        // straight into this address while settling the ack, and read leases
        // stay off the range until that copy is done.
        Some(unsafe { memory.as_ptr().add(begin) })
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        let begin = self.range(offset, data.len())?;
        let memory = self.bytes.read().expect("dense mem poisoned");
        unsafe {
            std::ptr::copy_nonoverlapping(
                data.as_ptr(),
                memory.as_ptr().add(begin),
                data.len(),
            );
        }
        Ok(())
    }

    fn shared_memory_handle(&self) -> Option<u64> {
        Some(self.bytes.read().expect("dense mem poisoned").handle())
    }
}
