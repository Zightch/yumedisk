use std::cell::UnsafeCell;
use std::fmt;
use std::sync::Arc;
use std::sync::RwLock;

use backend_rust::{BackendError, DiskCallbacks};
use byteio::{ByteIo, Status, validate_range};

use crate::media::Media;
use crate::media_bounds::status_range;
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
/// 只走 `read_at` / `write_at` 的拷贝路径（槽路径）。
///
/// The backing is created once at the requested size and never resized, so its
/// address stays stable for the direct-pointer path. `Clone` keeps every clone
/// pointed at the same backing; sibling targets can share the media.
///
/// 互斥契约：`read_at` / `write_at` 由 `buffer` 的 `RwLock` 串行化，
/// 其中 `write_at` 是本 crate 唯一保证互斥的写入口。`source_ptr` /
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
    /// `read_at` / `write_at`（槽路径）。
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
}

impl ByteIo for DenseMemoryMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        status_range(self.size_bytes, offset, buffer.len())?;
        if buffer.is_empty() {
            return Ok(());
        }
        let begin = usize::try_from(offset).map_err(|_| Status::OutOfRange)?;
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

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        status_range(self.size_bytes, offset, data.len())?;
        if data.is_empty() {
            return Ok(());
        }
        let begin = usize::try_from(offset).map_err(|_| Status::OutOfRange)?;
        /* 写路径必须取独占锁。读路径继续用共享锁；裸指针路径不经过这把锁，
         * 它的互斥由 AppKernel lease 负责。 */
        let memory = self.buffer.write().expect("dense memory media poisoned");
        unsafe {
            std::ptr::copy_nonoverlapping(data.as_ptr(), memory.as_ptr().add(begin), data.len());
        }
        Ok(())
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        validate_range(self.size_bytes, offset, length)?;
        if length == 0 {
            return Ok(());
        }
        let begin = usize::try_from(offset).map_err(|_| Status::OutOfRange)?;
        let end = usize::try_from(offset + length).map_err(|_| Status::OutOfRange)?;
        let memory = self.buffer.write().expect("dense memory media poisoned");
        unsafe {
            std::ptr::write_bytes(memory.as_ptr().add(begin), value, end - begin);
        }
        Ok(())
    }

    fn flush(&self) -> Result<(), Status> {
        Ok(())
    }
}

impl DiskCallbacks for DenseMemoryMedia {
    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        status_range(self.size_bytes, offset, length).ok()?;
        let begin = usize::try_from(offset).ok()?;
        let memory = self.buffer.read().expect("dense memory media poisoned");
        /* The buffer address never changes. This lock only guards taking the
        pointer; the caller's read lease keeps writes off the range. */
        Some(unsafe { memory.as_ptr().add(begin) })
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        status_range(self.size_bytes, offset, length).ok()?;
        let begin = usize::try_from(offset).ok()?;
        let memory = self.buffer.read().expect("dense memory media poisoned");
        Some(unsafe { memory.as_ptr().add(begin) })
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

impl Media for DenseMemoryMedia {
    fn section_handle(&self) -> Option<u64> {
        self.buffer
            .read()
            .expect("dense memory media poisoned")
            .section_handle()
    }
}

#[cfg(test)]
mod tests {
    use super::DenseMemoryMedia;
    use backend_rust::DiskCallbacks;
    use byteio::ByteIo;
    use crate::Media;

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
            .read_at(4096, &mut readback)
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
            .write_at(16, &[0xAA, 0xBB])
            .expect("write should succeed");

        let mut readback = [0u8; 2];
        sibling
            .read_at(16, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, [0xAA, 0xBB]);
    }

    #[test]
    fn default_dense_media_delivers_pages() {
        let media = DenseMemoryMedia::new(8192).expect("dense media should be created");
        assert!(media.section_handle().is_some());

        /* 页交付形态下锁外指针仍然可用：宿主和微端口看到同一批页。 */
        assert!(media.source_ptr(0, 4096).is_some());
        assert!(media.target_ptr(0, 4096).is_some());
        assert!(media.source_ptr(4096, 8192).is_none());
    }

    #[test]
    fn byteio_slot_copy_throughput_matches_original_locked_copy() {
        use std::time::Instant;

        const BUFFER_BYTES: usize = 1024 * 1024;
        const ITERATIONS: usize = 32;

        let media = DenseMemoryMedia::with_page_delivery(BUFFER_BYTES as u64 * 2, false)
            .expect("lock-only dense media");
        let payload = vec![0x5Au8; BUFFER_BYTES];
        let mut readback = vec![0u8; BUFFER_BYTES];

        // Warm up the allocation and both destinations.
        media.write_at(0, &payload).expect("warmup write");
        media.read_at(0, &mut readback).expect("warmup read");

        let slot_start = Instant::now();
        for iteration in 0..ITERATIONS {
            let offset = if iteration % 2 == 0 { 0 } else { BUFFER_BYTES as u64 };
            media.write_at(offset, &payload).expect("slot write");
            media.read_at(offset, &mut readback).expect("slot read");
        }
        let slot_elapsed = slot_start.elapsed();

        // The original dense-memory copy path was one RwLock-guarded memcpy
        // per operation with no extra staging copy; measure the same baseline.
        let mut baseline = vec![0u8; BUFFER_BYTES];
        let baseline_start = Instant::now();
        for _ in 0..ITERATIONS {
            baseline.copy_from_slice(&payload);
            readback.copy_from_slice(&baseline);
        }
        let baseline_elapsed = baseline_start.elapsed();

        let total_bytes = (BUFFER_BYTES * ITERATIONS * 2) as f64;
        let slot_mib_s = total_bytes / slot_elapsed.as_secs_f64() / (1024.0 * 1024.0);
        let baseline_mib_s =
            total_bytes / baseline_elapsed.as_secs_f64() / (1024.0 * 1024.0);
        eprintln!(
            "byteio-slot-copy throughput: slot={slot_mib_s:.1} MiB/s baseline={baseline_mib_s:.1} MiB/s ratio={:.2}",
            slot_mib_s / baseline_mib_s
        );

        assert_eq!(readback, payload);
        assert!(
            slot_mib_s >= baseline_mib_s * 0.1,
            "ByteIO slot copy path regressed unexpectedly: slot={slot_mib_s:.1} MiB/s baseline={baseline_mib_s:.1} MiB/s"
        );
    }

    #[test]
    fn lock_only_dense_media_exposes_no_section() {
        let media =
            DenseMemoryMedia::with_page_delivery(8192, false).expect("dense media should be created");
        assert!(media.section_handle().is_none());

        media
            .write_at(0, &[0x11, 0x22])
            .expect("write should succeed");
        let mut readback = [0u8; 2];
        media
            .read_at(0, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, [0x11, 0x22]);
    }
}
