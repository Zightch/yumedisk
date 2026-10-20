use std::collections::BTreeMap;
use std::sync::RwLock;

use backend_rust::BackendError;
use backend_rust::Media;
use backend_rust::SharedMemory;

const SPARSE_PAGE_BYTES: usize = 4096;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DenseMemoryMediaError {
    SizeExceedsProcessLimit,
    AllocationFailed,
}

pub struct DenseMemoryMedia {
    size_bytes: u64,
    buffer: RwLock<SharedMemory>,
}

impl DenseMemoryMedia {
    pub fn new(size_bytes: u64) -> Result<Self, DenseMemoryMediaError> {
        let _ = usize::try_from(size_bytes)
            .map_err(|_| DenseMemoryMediaError::SizeExceedsProcessLimit)?;

        let buffer =
            SharedMemory::new(size_bytes).map_err(|_| DenseMemoryMediaError::AllocationFailed)?;

        Ok(Self {
            size_bytes,
            buffer: RwLock::new(buffer),
        })
    }

    fn range(&self, offset: u64, length: usize) -> Result<usize, BackendError> {
        validate_range(self.size_bytes, offset, length)?;
        let begin = usize::try_from(offset).map_err(|_| BackendError::InvalidParameter)?;
        begin
            .checked_add(length)
            .ok_or(BackendError::InvalidParameter)?;
        Ok(begin)
    }
}

impl Media for DenseMemoryMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        let begin = self.range(offset, buffer.len())?;
        let memory = self.buffer.read().expect("dense memory media poisoned");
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
        let memory = self.buffer.read().expect("dense memory media poisoned");
        // The mapping address never changes; the caller holds a read lease
        // that keeps commits out for as long as it reads through this pointer.
        Some(unsafe { memory.as_ptr().add(begin) })
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        let begin = self.range(offset, length).ok()?;
        let memory = self.buffer.read().expect("dense memory media poisoned");
        // Same contract as `source_ptr`: the miniport copies a write payload
        // straight into this address while settling the ack, and read leases
        // stay off the range until that copy is done.
        Some(unsafe { memory.as_ptr().add(begin) })
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        let begin = self.range(offset, data.len())?;
        let memory = self.buffer.read().expect("dense memory media poisoned");
        unsafe {
            std::ptr::copy_nonoverlapping(data.as_ptr(), memory.as_ptr().add(begin), data.len());
        }
        Ok(())
    }

    fn shared_memory_handle(&self) -> Option<u64> {
        Some(
            self.buffer
                .read()
                .expect("dense memory media poisoned")
                .handle(),
        )
    }
}

pub struct SparseMemoryMedia {
    size_bytes: u64,
    pages: RwLock<BTreeMap<u64, Vec<u8>>>,
}

impl SparseMemoryMedia {
    pub fn new(size_bytes: u64) -> Self {
        Self {
            size_bytes,
            pages: RwLock::new(BTreeMap::new()),
        }
    }
}

impl Media for SparseMemoryMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        validate_range(self.size_bytes, offset, buffer.len())?;

        buffer.fill(0);

        let pages = self.pages.read().expect("sparse memory media poisoned");
        let mut current_offset = offset;
        let mut buffer_offset = 0usize;

        while buffer_offset < buffer.len() {
            let page_index = current_offset / SPARSE_PAGE_BYTES as u64;
            let page_offset = (current_offset % SPARSE_PAGE_BYTES as u64) as usize;
            let copy_length = (SPARSE_PAGE_BYTES - page_offset).min(buffer.len() - buffer_offset);

            if let Some(page) = pages.get(&page_index) {
                buffer[buffer_offset..buffer_offset + copy_length]
                    .copy_from_slice(&page[page_offset..page_offset + copy_length]);
            }

            current_offset += copy_length as u64;
            buffer_offset += copy_length;
        }

        Ok(())
    }

    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        validate_range(self.size_bytes, offset, length).ok()?;
        let (page_index, page_offset) = sparse_page_position(offset);
        if page_offset.checked_add(length)? > SPARSE_PAGE_BYTES {
            return None;
        }
        let pages = self.pages.read().expect("sparse memory media poisoned");
        let page = pages.get(&page_index)?;
        // A page Vec is allocated once at 4096 bytes and only ever written in
        // place, so its heap buffer never moves. The caller holds a read lease
        // that keeps commits out for as long as it reads through this pointer.
        Some(page[page_offset..].as_ptr())
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        validate_range(self.size_bytes, offset, length).ok()?;
        let (page_index, page_offset) = sparse_page_position(offset);
        if page_offset.checked_add(length)? > SPARSE_PAGE_BYTES {
            return None;
        }
        let mut pages = self.pages.write().expect("sparse memory media poisoned");
        let page = pages
            .entry(page_index)
            .or_insert_with(|| vec![0u8; SPARSE_PAGE_BYTES]);
        // Same contract as `source_ptr`: the page buffer is fixed-size and
        // never replaced or reallocated, and read leases stay off this range
        // until the miniport's copy is done.
        Some(page[page_offset..].as_ptr() as *mut u8)
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        validate_range(self.size_bytes, offset, data.len())?;

        let mut pages = self.pages.write().expect("sparse memory media poisoned");
        let mut current_offset = offset;
        let mut data_offset = 0usize;

        while data_offset < data.len() {
            let page_index = current_offset / SPARSE_PAGE_BYTES as u64;
            let page_offset = (current_offset % SPARSE_PAGE_BYTES as u64) as usize;
            let copy_length = (SPARSE_PAGE_BYTES - page_offset).min(data.len() - data_offset);

            let page = pages
                .entry(page_index)
                .or_insert_with(|| vec![0u8; SPARSE_PAGE_BYTES]);

            page[page_offset..page_offset + copy_length]
                .copy_from_slice(&data[data_offset..data_offset + copy_length]);

            current_offset += copy_length as u64;
            data_offset += copy_length;
        }

        Ok(())
    }
}

fn sparse_page_position(offset: u64) -> (u64, usize) {
    (
        offset / SPARSE_PAGE_BYTES as u64,
        (offset % SPARSE_PAGE_BYTES as u64) as usize,
    )
}

fn validate_range(size_bytes: u64, offset: u64, data_length: usize) -> Result<(), BackendError> {
    let request_length = u64::try_from(data_length).map_err(|_| BackendError::InvalidParameter)?;
    let end = offset
        .checked_add(request_length)
        .ok_or(BackendError::InvalidParameter)?;

    if end > size_bytes {
        return Err(BackendError::InvalidParameter);
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::DenseMemoryMedia;
    use super::SparseMemoryMedia;
    use backend_rust::Media;

    #[test]
    fn dense_media_exposes_stable_read_and_write_pointers() {
        let media = DenseMemoryMedia::new(8192).expect("dense media should be created");
        let payload = vec![0x5Au8; 4096];

        let target = media
            .target_ptr(4096, payload.len())
            .expect("dense media must expose a direct write target");
        unsafe {
            std::ptr::copy_nonoverlapping(payload.as_ptr(), target, payload.len());
        }

        let mut readback = vec![0u8; payload.len()];
        media
            .read_locked(4096, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, payload);

        let source = media
            .source_ptr(4096, payload.len())
            .expect("dense media must expose a direct read source");
        unsafe {
            assert_eq!(*source.add(payload.len() - 1), 0x5A);
        }

        assert!(media.target_ptr(4096, 8192).is_none());
        assert!(media.source_ptr(4096, 8192).is_none());
    }

    #[test]
    fn sparse_media_exposes_pointers_for_ranges_inside_one_page() {
        let media = SparseMemoryMedia::new(8192);
        let payload = vec![0xA5u8; 512];

        let target = media
            .target_ptr(1024, payload.len())
            .expect("in-page range must expose a direct write target");
        unsafe {
            std::ptr::copy_nonoverlapping(payload.as_ptr(), target, payload.len());
        }

        let mut readback = vec![0u8; payload.len()];
        media
            .read_locked(1024, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, payload);

        let source = media
            .source_ptr(1024, payload.len())
            .expect("materialized page must expose a direct read source");
        unsafe {
            assert_eq!(*source.add(payload.len() - 1), 0xA5);
        }

        // Ranges that straddle a page boundary cannot be served by one
        // pointer, so BackendRust takes the copy/stage path for them.
        assert!(media.target_ptr(4096 - 512, 1024).is_none());
        assert!(media.source_ptr(4096 - 512, 1024).is_none());
        assert!(media.source_ptr(8192, 1).is_none());
    }
}
