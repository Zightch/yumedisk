use std::cell::UnsafeCell;
use std::fmt;
use std::sync::Arc;
use std::sync::RwLock;

use backend_rust::BackendError;
use backend_rust::Media;

use crate::media_bounds::validate_range;
use crate::pagefile_section::PagefileSection;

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

/// Dense memory disk backed by one owned allocation.
///
/// 默认形态是**页交付**：字节放在页文件支撑的 section 里，微端口映射同一批
/// 页、按 SRB 直接锁页拷贝；`with_page_delivery(size, false)` 退回普通分配，
/// 只走 `read_locked` / `write_locked` 的拷贝路径（槽路径）。
///
/// The backing is created once at the requested size and never resized, so its
/// address stays stable for the direct-pointer path. `Clone` keeps every clone
/// pointed at the same backing; sibling targets can share the media.
///
/// 互斥契约：`read_locked` / `write_locked` 由 `buffer` 的 `RwLock` 串行化，
/// 其中 `write_locked` 是本 crate 唯一保证互斥的写入口。`source_ptr` /
/// `target_ptr` 返回的裸指针在锁释放之后才被使用，锁只覆盖“取指针”这一
/// 瞬间；裸指针路径的互斥由调用方的 AppKernel lease 负责（见 `Media` trait
/// 以及 `BackendRust` 里的 `media_readers` / `direct_writes`）。
#[derive(Debug, Clone)]
pub struct DenseMemoryMedia {
    size_bytes: u64,
    buffer: Arc<RwLock<DenseBacking>>,
}

enum DenseBacking {
    /* 页交付：页文件支撑的 section，句柄交给微端口。 */
    Section(PagefileSection),
    /* 槽路径：普通分配，不暴露 section。 */
    Owned(DenseBuffer),
}

// Both variants keep a fixed address; all shared access is governed by the
// `RwLock` and the AppKernel lease contract.
unsafe impl Send for DenseBacking {}
unsafe impl Sync for DenseBacking {}

impl fmt::Debug for DenseBacking {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Section(section) => write!(formatter, "{section:?}"),
            Self::Owned(buffer) => write!(formatter, "{buffer:?}"),
        }
    }
}

impl DenseBacking {
    fn as_ptr(&self) -> *mut u8 {
        match self {
            Self::Section(section) => section.as_ptr(),
            Self::Owned(buffer) => buffer.as_ptr(),
        }
    }

    fn section_handle(&self) -> Option<u64> {
        match self {
            Self::Section(section) => Some(section.handle()),
            Self::Owned(_) => None,
        }
    }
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
    /// 默认走页交付：微端口映射同一个页文件支撑的 section，按 SRB 直接锁页。
    pub fn new(size_bytes: u64) -> Result<Self, DenseMemoryMediaError> {
        Self::with_page_delivery(size_bytes, true)
    }

    /// `page_delivery = false` 退回普通分配：不暴露 section，读写只走
    /// `read_locked` / `write_locked`（槽路径）。
    pub fn with_page_delivery(
        size_bytes: u64,
        page_delivery: bool,
    ) -> Result<Self, DenseMemoryMediaError> {
        let len = usize::try_from(size_bytes)
            .map_err(|_| DenseMemoryMediaError::SizeExceedsProcessLimit)?;

        let backing = if page_delivery && len != 0 {
            let section = PagefileSection::new(size_bytes)
                .map_err(|_| DenseMemoryMediaError::AllocationFailed)?;
            DenseBacking::Section(section)
        } else {
            DenseBacking::Owned(DenseBuffer::new(len)?)
        };

        Ok(Self {
            size_bytes,
            buffer: Arc::new(RwLock::new(backing)),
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

    fn media_section_handle(&self) -> Option<u64> {
        self.buffer
            .read()
            .expect("dense memory media poisoned")
            .section_handle()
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

    #[test]
    fn default_dense_media_delivers_pages() {
        let media = DenseMemoryMedia::new(8192).expect("dense media should be created");
        assert!(media.media_section_handle().is_some());

        /* 页交付形态下锁外指针仍然可用：宿主和微端口看到同一批页。 */
        assert!(media.source_ptr(0, 4096).is_some());
        assert!(media.target_ptr(0, 4096).is_some());
        assert!(media.source_ptr(4096, 8192).is_none());
    }

    #[test]
    fn lock_only_dense_media_exposes_no_section() {
        let media =
            DenseMemoryMedia::with_page_delivery(8192, false).expect("dense media should be created");
        assert!(media.media_section_handle().is_none());

        media
            .write_locked(0, &[0x11, 0x22])
            .expect("write should succeed");
        let mut readback = [0u8; 2];
        media
            .read_locked(0, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, [0x11, 0x22]);
    }
}
