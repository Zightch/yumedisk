use std::collections::BTreeMap;
use std::sync::RwLock;

use backend_rust::{BackendError, DiskCallbacks};
use byteio::{ByteIo, Status, validate_range};

use crate::media::Media;
use crate::media_bounds::status_range;

const SPARSE_PAGE_BYTES: usize = 4096;

/// Sparse memory disk: pages are allocated on first write.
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

impl ByteIo for SparseMemoryMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        status_range(self.size_bytes, offset, buffer.len())?;
        if buffer.is_empty() {
            return Ok(());
        }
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

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        status_range(self.size_bytes, offset, data.len())?;
        if data.is_empty() {
            return Ok(());
        }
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

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        validate_range(self.size_bytes, offset, length)?;
        if length == 0 {
            return Ok(());
        }
        let mut pages = self.pages.write().expect("sparse memory media poisoned");
        let mut current_offset = offset;
        let mut remaining = length;
        while remaining > 0 {
            let page_index = current_offset / SPARSE_PAGE_BYTES as u64;
            let page_offset = (current_offset % SPARSE_PAGE_BYTES as u64) as usize;
            let chunk = ((SPARSE_PAGE_BYTES - page_offset) as u64).min(remaining) as usize;
            let page = pages
                .entry(page_index)
                .or_insert_with(|| vec![0u8; SPARSE_PAGE_BYTES]);
            page[page_offset..page_offset + chunk].fill(value);
            current_offset += chunk as u64;
            remaining -= chunk as u64;
        }
        Ok(())
    }

    fn flush(&self) -> Result<(), Status> {
        Ok(())
    }
}

impl DiskCallbacks for SparseMemoryMedia {
    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        status_range(self.size_bytes, offset, length).ok()?;
        let (page_index, page_offset) = sparse_page_position(offset);
        if page_offset.checked_add(length)? > SPARSE_PAGE_BYTES {
            return None;
        }
        let pages = self.pages.read().expect("sparse memory media poisoned");
        let page = pages.get(&page_index)?;
        Some(page[page_offset..].as_ptr())
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        status_range(self.size_bytes, offset, length).ok()?;
        let (page_index, page_offset) = sparse_page_position(offset);
        if page_offset.checked_add(length)? > SPARSE_PAGE_BYTES {
            return None;
        }
        let mut pages = self.pages.write().expect("sparse memory media poisoned");
        let page = pages
            .entry(page_index)
            .or_insert_with(|| vec![0u8; SPARSE_PAGE_BYTES]);
        Some(page[page_offset..].as_ptr() as *mut u8)
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        let count = writes.len();
        for (offset, data) in writes {
            self.write_at(offset, &data)
                .map_err(|_| BackendError::InvalidParameter)?;
        }
        Ok(count)
    }
}

impl Media for SparseMemoryMedia {}

fn sparse_page_position(offset: u64) -> (u64, usize) {
    (
        offset / SPARSE_PAGE_BYTES as u64,
        (offset % SPARSE_PAGE_BYTES as u64) as usize,
    )
}

#[cfg(test)]
mod tests {
    use super::SparseMemoryMedia;
    use backend_rust::DiskCallbacks;
    use byteio::ByteIo;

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
            .read_at(1024, &mut readback)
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
