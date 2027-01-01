//! BackendRust host boundary: mutually exclusive Slot(ByteIO) or Page(Section)
//! access plus independent lifecycle callbacks. This crate does not depend on
//! any application Media type.

use std::sync::Arc;

use byteio::ByteIo;

use crate::error::BackendError;

/// One page-delivery section supplied by the host.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Section {
    pub handle: u64,
    pub size_bytes: u64,
}

/// How a disk reaches its backing bytes.
///
/// `Slot` calls the standard ByteIO four operations; `Page` hands the kernel a
/// section handle. The two variants are mutually exclusive by construction.
pub enum DiskAccess {
    Slot(Arc<dyn ByteIo>),
    Page(Section),
}

impl DiskAccess {
    pub(crate) fn size_bytes(&self) -> u64 {
        match self {
            Self::Slot(io) => io.size_bytes(),
            Self::Page(section) => section.size_bytes,
        }
    }

    pub(crate) fn page_section(&self) -> Option<Section> {
        match self {
            Self::Slot(_) => None,
            Self::Page(section) => Some(*section),
        }
    }
}

/// Host callbacks independent from the backend I/O access path.
///
/// `source_ptr`/`target_ptr` are an optional slot-path performance capability
/// and are never part of ByteIO. `flush_page` carries the mapping flush and
/// file sync confirmation for Page delivery so its failures are observable.
pub trait DiskCallbacks: Send + Sync + 'static {
    fn source_ptr(&self, _offset: u64, _length: usize) -> Option<*const u8> {
        None
    }

    fn target_ptr(&self, _offset: u64, _length: usize) -> Option<*mut u8> {
        None
    }

    fn cache_busy(&self) -> bool {
        false
    }

    fn discard_pending(&self) {}

    /// Adopt acknowledged-but-uncommitted staged writes during safe eject.
    /// Returning an error keeps the records owned by the disk for retry.
    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        if writes.is_empty() {
            Ok(0)
        } else {
            Err(BackendError::InvalidParameter)
        }
    }

    fn adopted_count(&self) -> usize {
        0
    }

    /// Flush and synchronize a Page-delivery mapping/file. Skipped for Slot.
    fn flush_page(&self) -> Result<(), BackendError> {
        Ok(())
    }
}
