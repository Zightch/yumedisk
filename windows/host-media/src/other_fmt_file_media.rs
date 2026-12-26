//! Media adapter for image format plugins.
//!
//! The application layer opens an `img_io` through a format plugin and hands
//! the finished object to [`OtherFmtFileMedia`]. This module only knows the
//! minimal `img_io` callback layout: it serializes every plugin callback,
//! presents the logical disk through [`backend_rust::Media`], and keeps an
//! opaque owner alive until after `img_io.close` returns.

use std::ffi::c_void;
use std::sync::Mutex;
use std::sync::PoisonError;

use backend_rust::BackendError;
use backend_rust::Media;
use backend_rust::SECTOR_ALIGNMENT_BYTES;

use crate::media_bounds::validate_range;

/// Return status shared by the public `img_io` C ABI.
pub type ImgStatus = i32;

/// Minimal C layout of the public `img_io` object.
///
/// The field order and types mirror `mkfs/include/img/img_io.h`. The
/// application layer constructs this object before handing it to
/// [`OtherFmtFileMedia`]; this crate does not discover formats or load
/// plugins.
#[repr(C)]
pub struct ImgIo {
    pub context: *mut c_void,
    pub size_bytes: u64,
    pub read_at: Option<unsafe extern "C" fn(*mut ImgIo, u64, *mut c_void, usize) -> ImgStatus>,
    pub write_at: Option<unsafe extern "C" fn(*mut ImgIo, u64, *const c_void, usize) -> ImgStatus>,
    pub fill_range: Option<unsafe extern "C" fn(*mut ImgIo, u64, u64, u8) -> ImgStatus>,
    pub resize: Option<unsafe extern "C" fn(*mut ImgIo, u64) -> ImgStatus>,
    pub flush: Option<unsafe extern "C" fn(*mut ImgIo) -> ImgStatus>,
    pub close: Option<unsafe extern "C" fn(*mut ImgIo)>,
}

// The object is only accessed while holding the `OtherFmtFileMedia` callback
// mutex, so moving it between threads is safe.
unsafe impl Send for ImgIo {}

impl Default for ImgIo {
    fn default() -> Self {
        Self {
            context: std::ptr::null_mut(),
            size_bytes: 0,
            read_at: None,
            write_at: None,
            fill_range: None,
            resize: None,
            flush: None,
            close: None,
        }
    }
}

impl ImgIo {
    /// Whether all six public `img_io` callbacks are present.
    pub fn is_complete(&self) -> bool {
        self.read_at.is_some()
            && self.write_at.is_some()
            && self.fill_range.is_some()
            && self.resize.is_some()
            && self.flush.is_some()
            && self.close.is_some()
    }

    /// Call the plugin close callback once and clear the object.
    ///
    /// # Safety
    /// The caller must own the `img_io` object and must not use it after this
    /// call. The plugin must own any context referenced by `context`.
    pub unsafe fn close_io(&mut self) {
        if let Some(close) = self.close {
            unsafe {
                close(self as *mut ImgIo);
            }
        }
        *self = ImgIo::default();
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum OtherFmtFileMediaError {
    IncompleteIo,
    EmptyCapacity,
    UnalignedCapacity { size_bytes: u64 },
}

/// Media backed by an already-opened plugin `img_io`.
///
/// Every plugin callback runs under one mutex, so a single plugin instance is
/// never entered concurrently. Direct pointer and section delivery are not
/// implemented, which keeps BackendRust on its slot path.
pub struct OtherFmtFileMedia {
    io: Mutex<ImgIo>,
    size_bytes: u64,
    read_only: bool,
    /* Dropped after `Drop::drop` returns, so the plugin module outlives the
    `img_io.close` call. */
    _keepalive: Box<dyn Send + Sync>,
}

impl OtherFmtFileMedia {
    /// Wrap an opened `img_io`.
    ///
    /// `keepalive` is an opaque owner supplied by the application layer; it is
    /// dropped after `img_io.close`. On error the `img_io` is closed before
    /// returning and `keepalive` is dropped afterwards.
    pub fn new(
        mut io: ImgIo,
        keepalive: Box<dyn Send + Sync>,
        force_read_only: bool,
    ) -> Result<Self, OtherFmtFileMediaError> {
        if !io.is_complete() {
            unsafe {
                io.close_io();
            }
            return Err(OtherFmtFileMediaError::IncompleteIo);
        }
        if io.size_bytes == 0 {
            unsafe {
                io.close_io();
            }
            return Err(OtherFmtFileMediaError::EmptyCapacity);
        }
        let alignment = u64::from(SECTOR_ALIGNMENT_BYTES);
        if io.size_bytes % alignment != 0 {
            let size_bytes = io.size_bytes;
            unsafe {
                io.close_io();
            }
            return Err(OtherFmtFileMediaError::UnalignedCapacity { size_bytes });
        }

        Ok(Self {
            size_bytes: io.size_bytes,
            io: Mutex::new(io),
            read_only: force_read_only,
            _keepalive: keepalive,
        })
    }
}

impl Media for OtherFmtFileMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        if buffer.is_empty() {
            return Ok(());
        }
        validate_range(self.size_bytes, offset, buffer.len())?;

        let mut io = self
            .io
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let read_at = io.read_at.ok_or(BackendError::InvalidParameter)?;
        let status = unsafe {
            read_at(
                &mut *io as *mut ImgIo,
                offset,
                buffer.as_mut_ptr().cast::<c_void>(),
                buffer.len(),
            )
        };
        if status != 0 {
            return Err(BackendError::InvalidParameter);
        }
        Ok(())
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        if data.is_empty() {
            return Ok(());
        }
        validate_range(self.size_bytes, offset, data.len())?;
        if self.read_only {
            return Err(BackendError::InvalidParameter);
        }

        let mut io = self
            .io
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let write_at = io.write_at.ok_or(BackendError::InvalidParameter)?;
        let status = unsafe {
            write_at(
                &mut *io as *mut ImgIo,
                offset,
                data.as_ptr().cast::<c_void>(),
                data.len(),
            )
        };
        if status != 0 {
            return Err(BackendError::InvalidParameter);
        }
        Ok(())
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        let count = writes.len();
        if count == 0 {
            return Ok(0);
        }

        let mut io = self
            .io
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        for (offset, data) in writes {
            if data.is_empty() {
                continue;
            }
            validate_range(self.size_bytes, offset, data.len())?;
            if self.read_only {
                return Err(BackendError::InvalidParameter);
            }
            let write_at = io.write_at.ok_or(BackendError::InvalidParameter)?;
            let status = unsafe {
                write_at(
                    &mut *io as *mut ImgIo,
                    offset,
                    data.as_ptr().cast::<c_void>(),
                    data.len(),
                )
            };
            if status != 0 {
                return Err(BackendError::InvalidParameter);
            }
        }
        let flush = io.flush.ok_or(BackendError::InvalidParameter)?;
        let status = unsafe { flush(&mut *io as *mut ImgIo) };
        if status != 0 {
            return Err(BackendError::InvalidParameter);
        }
        Ok(count)
    }
}

impl Drop for OtherFmtFileMedia {
    fn drop(&mut self) {
        let mut io = self
            .io
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        if let Some(flush) = io.flush {
            /* Drop cannot report a flush failure; still close afterwards. */
            let _ = unsafe { flush(&mut *io as *mut ImgIo) };
        }
        unsafe {
            io.close_io();
        }
    }
}

#[cfg(test)]
mod tests {
    use std::ffi::c_void;
    use std::sync::Arc;
    use std::sync::Mutex;
    use std::sync::atomic::AtomicBool;
    use std::sync::atomic::Ordering;

    use backend_rust::BackendError;
    use backend_rust::Media;

    use super::ImgIo;
    use super::OtherFmtFileMedia;
    use super::OtherFmtFileMediaError;

    struct TestIo {
        data: Arc<Mutex<Vec<u8>>>,
        read_only: bool,
        events: Arc<Mutex<Vec<String>>>,
        fail_read: bool,
        fail_write: bool,
        fail_flush: bool,
        active: Arc<AtomicBool>,
        overlap: Arc<AtomicBool>,
    }

    struct TestKeepalive {
        events: Arc<Mutex<Vec<String>>>,
    }

    impl Drop for TestKeepalive {
        fn drop(&mut self) {
            self.events
                .lock()
                .expect("events lock")
                .push("keepalive".to_string());
        }
    }

    struct TestContext {
        io: ImgIo,
        overlap: Arc<AtomicBool>,
    }

    fn test_io_context(io: &ImgIo) -> &mut TestIo {
        unsafe { &mut *((*io).context as *mut TestIo) }
    }

    fn enter(context: &TestIo) {
        if context.active.swap(true, Ordering::SeqCst) {
            context.overlap.store(true, Ordering::SeqCst);
        }
        context
            .events
            .lock()
            .expect("events lock")
            .push("callback".to_string());
    }

    fn leave(context: &TestIo) {
        context.active.store(false, Ordering::SeqCst);
    }

    unsafe extern "C" fn test_read_at(
        io: *mut ImgIo,
        offset: u64,
        data: *mut c_void,
        length: usize,
    ) -> i32 {
        let context = unsafe { test_io_context(&*io) };
        enter(context);
        let result = if context.fail_read {
            5
        } else {
            let start = offset as usize;
            let bytes = context.data.lock().expect("data lock");
            if start + length > bytes.len() {
                2
            } else {
                unsafe {
                    std::ptr::copy_nonoverlapping(
                        bytes.as_ptr().add(start),
                        data.cast::<u8>(),
                        length,
                    );
                }
                0
            }
        };
        leave(context);
        result
    }

    unsafe extern "C" fn test_write_at(
        io: *mut ImgIo,
        offset: u64,
        data: *const c_void,
        length: usize,
    ) -> i32 {
        let context = unsafe { test_io_context(&*io) };
        enter(context);
        let result = if context.read_only || context.fail_write {
            6
        } else {
            let start = offset as usize;
            let mut bytes = context.data.lock().expect("data lock");
            if start + length > bytes.len() {
                2
            } else {
                let input = unsafe { std::slice::from_raw_parts(data.cast::<u8>(), length) };
                bytes[start..start + length].copy_from_slice(input);
                0
            }
        };
        leave(context);
        result
    }

    unsafe extern "C" fn test_fill_range(
        io: *mut ImgIo,
        offset: u64,
        length: u64,
        value: u8,
    ) -> i32 {
        let context = unsafe { test_io_context(&*io) };
        enter(context);
        let result = if context.read_only {
            6
        } else {
            let start = offset as usize;
            let end = start + length as usize;
            let mut bytes = context.data.lock().expect("data lock");
            if end > bytes.len() {
                2
            } else {
                bytes[start..end].fill(value);
                0
            }
        };
        leave(context);
        result
    }

    unsafe extern "C" fn test_resize(_io: *mut ImgIo, _size_bytes: u64) -> i32 {
        6
    }

    unsafe extern "C" fn test_flush(io: *mut ImgIo) -> i32 {
        let context = unsafe { test_io_context(&*io) };
        enter(context);
        context
            .events
            .lock()
            .expect("events lock")
            .push("flush".to_string());
        leave(context);
        if context.fail_flush { 5 } else { 0 }
    }

    unsafe extern "C" fn test_close(io: *mut ImgIo) {
        unsafe {
            let context_ptr = (*io).context as *mut TestIo;
            if !context_ptr.is_null() {
                let context = Box::from_raw(context_ptr);
                context
                    .events
                    .lock()
                    .expect("events lock")
                    .push("close".to_string());
                drop(context);
            }
            std::ptr::write_bytes(io, 0, 1);
        }
    }

    fn make_io(
        _name: &str,
        size_bytes: u64,
        read_only: bool,
    ) -> (TestContext, Arc<Mutex<Vec<String>>>, Arc<Mutex<Vec<u8>>>) {
        let events = Arc::new(Mutex::new(Vec::new()));
        let data = Arc::new(Mutex::new(vec![0u8; size_bytes as usize]));
        let overlap = Arc::new(AtomicBool::new(false));
        let context = Box::new(TestIo {
            data: Arc::clone(&data),
            read_only,
            events: Arc::clone(&events),
            fail_read: false,
            fail_write: false,
            fail_flush: false,
            active: Arc::new(AtomicBool::new(false)),
            overlap: Arc::clone(&overlap),
        });
        let context_ptr = Box::into_raw(context);
        let io = ImgIo {
            context: context_ptr.cast::<c_void>(),
            size_bytes,
            read_at: Some(test_read_at),
            write_at: Some(test_write_at),
            fill_range: Some(test_fill_range),
            resize: Some(test_resize),
            flush: Some(test_flush),
            close: Some(test_close),
        };
        (
            TestContext {
                io,
                overlap,
            },
            events,
            data,
        )
    }

    fn make_media(
        context: TestContext,
        events: &Arc<Mutex<Vec<String>>>,
        force_read_only: bool,
    ) -> OtherFmtFileMedia {
        let keepalive = Box::new(TestKeepalive {
            events: Arc::clone(events),
        });
        OtherFmtFileMedia::new(context.io, keepalive, force_read_only)
            .expect("media construction should succeed")
    }

    #[test]
    fn read_write_round_trip_and_range_checks() {
        let (context, events, data) = make_io("rw", 1024, false);
        let media = make_media(context, &events, false);

        let payload = b"hello plugin media";
        media
            .write_locked(512, payload)
            .expect("write inside capacity should succeed");
        assert_eq!(&data.lock().expect("data lock")[512..512 + payload.len()], payload);

        let mut readback = vec![0u8; payload.len()];
        media
            .read_locked(512, &mut readback)
            .expect("read inside capacity should succeed");
        assert_eq!(&readback, payload);

        assert_eq!(
            media.write_locked(1023, &[1, 2]).expect_err("past end"),
            BackendError::InvalidParameter
        );
        assert_eq!(
            media.read_locked(0, &mut [0u8; 2048]).expect_err("past end"),
            BackendError::InvalidParameter
        );
        assert_eq!(
            media
                .read_locked(u64::MAX, &mut [0u8; 1])
                .expect_err("offset overflow"),
            BackendError::InvalidParameter
        );
        media.write_locked(1024, &[]).expect("empty write at end");
        media.read_locked(1024, &mut []).expect("empty read at end");
    }

    #[test]
    fn read_only_rejects_writes_but_allows_reads() {
        let (context, events, _data) = make_io("ro", 1024, true);
        let media = make_media(context, &events, true);
        assert_eq!(
            media.write_locked(0, &[1]).expect_err("read-only write"),
            BackendError::InvalidParameter
        );
        assert_eq!(
            media
                .adopt_pending(vec![(0, vec![1, 2])])
                .expect_err("read-only adopt"),
            BackendError::InvalidParameter
        );
        assert_eq!(
            media.adopt_pending(Vec::new()).expect("empty adopt"),
            0
        );
        let mut buffer = vec![0u8; 16];
        media.read_locked(0, &mut buffer).expect("read-only read");
    }

    #[test]
    fn capacity_must_be_nonzero_and_aligned() {
        let incomplete = ImgIo {
            size_bytes: 512,
            ..ImgIo::default()
        };
        assert_eq!(
            OtherFmtFileMedia::new(incomplete, Box::new(()), false).err(),
            Some(OtherFmtFileMediaError::IncompleteIo)
        );

        let (context, events, _data) = make_io("empty", 0, false);
        assert_eq!(
            OtherFmtFileMedia::new(context.io, Box::new(()), false).err(),
            Some(OtherFmtFileMediaError::EmptyCapacity)
        );
        /* Constructor closes the io it rejected. */
        {
            let log = events.lock().expect("events lock");
            assert_eq!(log.last().map(String::as_str), Some("close"));
        }

        let (mut context, events, _data) = make_io("unaligned", 512, false);
        context.io.size_bytes = 513;
        assert_eq!(
            OtherFmtFileMedia::new(context.io, Box::new(()), false).err(),
            Some(OtherFmtFileMediaError::UnalignedCapacity { size_bytes: 513 })
        );
        assert_eq!(
            events.lock().expect("events lock").last().map(String::as_str),
            Some("close")
        );
    }

    #[test]
    fn plugin_status_maps_to_invalid_parameter() {
        let (mut context, events, _data) = make_io("status", 512, false);
        let io_ptr = &mut context.io as *mut ImgIo;
        unsafe {
            let test_io = &mut *((*io_ptr).context as *mut TestIo);
            test_io.fail_read = true;
            test_io.fail_write = true;
            test_io.fail_flush = true;
        }
        let media = make_media(context, &events, false);
        let mut buffer = [0u8; 16];
        assert_eq!(
            media.read_locked(0, &mut buffer).expect_err("read failure"),
            BackendError::InvalidParameter
        );
        assert_eq!(
            media.write_locked(0, &[1]).expect_err("write failure"),
            BackendError::InvalidParameter
        );
        assert_eq!(
            media
                .adopt_pending(vec![(0, vec![1])])
                .expect_err("flush failure"),
            BackendError::InvalidParameter
        );
    }

    #[test]
    fn adopt_pending_writes_then_flushes() {
        let (context, events, data) = make_io("adopt", 1024, false);
        let media = make_media(context, &events, false);
        let count = media
            .adopt_pending(vec![(0, vec![0xAA; 16]), (512, vec![0x55; 4])])
            .expect("adopt should succeed");
        assert_eq!(count, 2);
        {
            let bytes = data.lock().expect("data lock");
            assert!(bytes[..16].iter().all(|byte| *byte == 0xAA));
            assert!(bytes[512..516].iter().all(|byte| *byte == 0x55));
        }
        let log = events.lock().expect("events lock").clone();
        assert_eq!(log.last().map(String::as_str), Some("flush"));
    }

    #[test]
    fn drop_flushes_closes_then_releases_keepalive() {
        let (context, events, _data) = make_io("drop", 1024, false);
        let media = make_media(context, &events, false);
        drop(media);
        let log = events.lock().expect("events lock").clone();
        assert_eq!(&log[log.len() - 3..], &["flush", "close", "keepalive"]);
    }

    #[test]
    fn drop_closes_even_when_flush_fails() {
        let (mut context, events, _data) = make_io("drop-flush-fail", 1024, false);
        let io_ptr = &mut context.io as *mut ImgIo;
        unsafe {
            let test_io = &mut *((*io_ptr).context as *mut TestIo);
            test_io.fail_flush = true;
        }
        let media = make_media(context, &events, false);
        drop(media);
        let log = events.lock().expect("events lock").clone();
        assert_eq!(&log[log.len() - 3..], &["flush", "close", "keepalive"]);
    }

    #[test]
    fn media_uses_slot_path_without_direct_pointers() {
        let (context, events, _data) = make_io("slot", 4096, false);
        let media = make_media(context, &events, false);
        assert!(media.source_ptr(0, 512).is_none());
        assert!(media.target_ptr(0, 512).is_none());
        assert!(media.media_section_handle().is_none());
    }

    #[test]
    fn callbacks_are_serialized_across_threads() {
        let (context, events, _data) = make_io("serial", 4096, false);
        let overlap = Arc::clone(&context.overlap);
        let media = make_media(context, &events, false);

        std::thread::scope(|scope| {
            for _ in 0..4 {
                let media = &media;
                scope.spawn(move || {
                    let mut buffer = [0u8; 64];
                    for _ in 0..200 {
                        media.read_locked(0, &mut buffer).expect("read");
                        media.write_locked(0, &buffer).expect("write");
                    }
                });
            }
        });
        assert!(
            !overlap.load(Ordering::SeqCst),
            "plugin callbacks must not overlap"
        );
    }
}
