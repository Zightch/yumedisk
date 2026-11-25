use std::cell::UnsafeCell;
use std::fmt;
use std::sync::Arc;
use std::sync::RwLock;

use backend_rust::BackendError;
use backend_rust::Media;

use crate::media_bounds::validate_range;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DenseMemoryMediaError {
    SizeExceedsProcessLimit,
    AllocationFailed,
}

impl fmt::Display for DenseMemoryMediaError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::SizeExceedsProcessLimit => {
                write!(formatter, "dense-memory-size-exceeds-process-limit")
            }
            Self::AllocationFailed => write!(formatter, "dense-memory-allocation-failed"),
        }
    }
}

impl std::error::Error for DenseMemoryMediaError {}

/// Dense memory disk backed by one owned buffer.
///
/// The allocation is created once at the requested size and never resized, so
/// its address stays stable for the direct-pointer path. `Clone` keeps every
/// clone pointed at the same allocation; sibling targets can share the media.
///
/// 互斥契约：`read_locked` / `write_locked` 由 `buffer` 的 `RwLock` 串行化，
/// 其中 `write_locked` 是本 crate 唯一保证互斥的写入口。`source_ptr` /
/// `target_ptr` 返回的裸指针在锁释放之后才被使用，锁只覆盖“取指针”这一
/// 瞬间；裸指针路径的互斥由调用方的 AppKernel lease 负责（见 `Media` trait
/// 以及 `BackendRust` 里的 `media_readers` / `direct_writes`）。
#[derive(Debug, Clone)]
pub struct DenseMemoryMedia {
    size_bytes: u64,
    buffer: Arc<RwLock<DenseBuffer>>,
}

struct DenseBuffer {
    bytes: UnsafeCell<Box<[u8]>>,
}

// The allocation never moves, so sharing the raw address is sound as long as
// accesses do not alias: locked copies are serialized by the `RwLock`, while
// direct-pointer copies are serialized by the AppKernel lease contract.
unsafe impl Send for DenseBuffer {}
unsafe impl Sync for DenseBuffer {}

impl fmt::Debug for DenseBuffer {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        let bytes: &[u8] = unsafe { &*self.bytes.get() };
        formatter
            .debug_struct("DenseBuffer")
            .field("len", &bytes.len())
            .finish()
    }
}

impl DenseBuffer {
    fn new(len: usize) -> Result<Self, DenseMemoryMediaError> {
        let mut bytes = Vec::new();
        bytes
            .try_reserve_exact(len)
            .map_err(|_| DenseMemoryMediaError::AllocationFailed)?;
        bytes.resize(len, 0u8);
        Ok(Self {
            bytes: UnsafeCell::new(bytes.into_boxed_slice()),
        })
    }

    fn as_ptr(&self) -> *mut u8 {
        // SAFETY: the allocation is fixed and callers obey the media lease
        // contract; the RwLock is the outer synchronization point.
        unsafe { (*self.bytes.get()).as_mut_ptr() }
    }
}

impl DenseMemoryMedia {
    pub fn new(size_bytes: u64) -> Result<Self, DenseMemoryMediaError> {
        let _ = usize::try_from(size_bytes)
            .map_err(|_| DenseMemoryMediaError::SizeExceedsProcessLimit)?;

        let len = usize::try_from(size_bytes)
            .map_err(|_| DenseMemoryMediaError::SizeExceedsProcessLimit)?;
        let buffer = DenseBuffer::new(len)?;

        Ok(Self {
            size_bytes,
            buffer: Arc::new(RwLock::new(buffer)),
        })
    }

    fn range(&self, offset: u64, length: usize) -> Result<usize, BackendError> {
        validate_range(self.size_bytes, offset, length)?;
        usize::try_from(offset).map_err(|_| BackendError::InvalidParameter)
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
        // The buffer address never changes. This lock only guards taking the
        // pointer; the caller's read lease is what keeps `write_locked` (and
        // direct write targets) off the range for as long as it reads through
        // this address.
        Some(unsafe { memory.as_ptr().add(begin) })
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        let begin = self.range(offset, length).ok()?;
        let memory = self.buffer.read().expect("dense memory media poisoned");
        // Same contract as `source_ptr`: the miniport copies a write payload
        // straight into this address while settling the ack. The lock only
        // covers handing out the address; the caller's AppKernel lease
        // (`direct_writes` in BackendRust) keeps read leases off the range
        // until that copy is done.
        Some(unsafe { memory.as_ptr().add(begin) })
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        let begin = self.range(offset, data.len())?;
        /* 写路径必须取独占锁。`DenseBuffer` 用 `UnsafeCell` 绕过借用检查，
        如果这里只拿 `read()`，两个 clone（或一读一写）会同时持有指向同一块
        内存的共享引用并写入，这是可证明的未定义行为，而不只是逻辑竞争。
        读路径继续用 `read()`；裸指针路径不经过这把锁，它的互斥由 AppKernel
        lease 负责。 */
        let memory = self.buffer.write().expect("dense memory media poisoned");
        unsafe {
            std::ptr::copy_nonoverlapping(
                data.as_ptr(),
                memory.as_ptr().add(begin),
                data.len(),
            );
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::DenseMemoryMedia;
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
    fn clones_share_the_same_buffer() {
        let media = DenseMemoryMedia::new(4096).expect("dense media should be created");
        let sibling = media.clone();

        media
            .write_locked(16, &[0xAA, 0xBB])
            .expect("write should succeed");

        let mut readback = [0u8; 2];
        sibling
            .read_locked(16, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, [0xAA, 0xBB]);
    }
}
