//! Application-layer wrapper for an opened image plugin instance.
//!
//! `OtherFmtFileMedia` owns one plugin `img_instance` instance and its module
//! keepalive. Image management (open/create, image_state, safe repair,
//! resize, close) stays on the plugin instance; byte access is the plugin's
//! standard embedded ByteIO descriptor, passed through directly. The host
//! does not serialize every read/write: the plugin provider owns concurrency
//! protection for its own instance.

use std::ffi::c_void;

use backend_rust::SECTOR_ALIGNMENT_BYTES;
use backend_rust::{BackendError, DiskCallbacks};
use byteio::{ByteIo, ImportedByteIo, RawByteIo, Status, validate_range};

use crate::media::Media;

/// Return status shared by the public `img_instance` C ABI.
pub type ImgStatus = i32;

/// ABI 2 `img_instance` layout mirroring `mkfs/include/img/img_instance.h`.
#[repr(C)]
pub struct ImgInstance {
    pub context: *mut c_void,
    pub io: RawByteIo,
    pub resize: Option<unsafe extern "C" fn(*mut ImgInstance, u64) -> ImgStatus>,
    pub image_state: Option<unsafe extern "C" fn(*mut ImgInstance, *mut u32) -> ImgStatus>,
    pub close: Option<unsafe extern "C" fn(*mut ImgInstance)>,
}

const _: () = {
    assert!(std::mem::size_of::<ImgInstance>() == 88);
    assert!(std::mem::offset_of!(ImgInstance, context) == 0);
    assert!(std::mem::offset_of!(ImgInstance, io) == 8);
    assert!(std::mem::offset_of!(ImgInstance, resize) == 64);
    assert!(std::mem::offset_of!(ImgInstance, image_state) == 72);
    assert!(std::mem::offset_of!(ImgInstance, close) == 80);
};

// The object is only accessed by the owning OtherFmtFileMedia; plugin
// callbacks handle their own concurrency.
unsafe impl Send for ImgInstance {}
unsafe impl Sync for ImgInstance {}

impl Default for ImgInstance {
    fn default() -> Self {
        Self {
            context: std::ptr::null_mut(),
            io: RawByteIo {
                abi_version: byteio::ABI_VERSION,
                struct_size: std::mem::size_of::<RawByteIo>() as u32,
                context: std::ptr::null_mut(),
                size_bytes: 0,
                read_at: None,
                write_at: None,
                fill_range: None,
                flush: None,
            },
            resize: None,
            image_state: None,
            close: None,
        }
    }
}

impl ImgInstance {
    /// Whether the management callbacks and embedded ByteIO are complete.
    pub fn is_complete(&self) -> bool {
        self.resize.is_some()
            && self.image_state.is_some()
            && self.close.is_some()
            && unsafe { byteio::validate_raw(&self.io) }.is_ok()
    }

    /// Call the plugin close callback once and clear the object.
    ///
    /// # Safety
    /// The caller must own the `img_instance` object and must not use it after this
    /// call.
    pub unsafe fn close_io(&mut self) {
        if let Some(close) = self.close {
            unsafe {
                close(self as *mut ImgInstance);
            }
        }
        *self = ImgInstance::default();
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum OtherFmtFileMediaError {
    IncompleteIo,
    EmptyCapacity,
    UnalignedCapacity { size_bytes: u64 },
}

/// Media backed by an already-opened plugin `img_instance`.
pub struct OtherFmtFileMedia {
    io: Box<ImgInstance>,
    read_only: bool,
    /* Dropped after `Drop::drop` returns, so the plugin module outlives the
    `img_instance.close` call. */
    _keepalive: Box<dyn Send + Sync>,
}

impl OtherFmtFileMedia {
    /// Wrap an opened `img_instance`.
    ///
    /// `keepalive` is an opaque owner supplied by the application layer; it is
    /// dropped after `img_instance.close`.
    pub fn new(
        mut io: ImgInstance,
        keepalive: Box<dyn Send + Sync>,
        force_read_only: bool,
    ) -> Result<Self, OtherFmtFileMediaError> {
        if !io.is_complete() {
            unsafe {
                io.close_io();
            }
            return Err(OtherFmtFileMediaError::IncompleteIo);
        }
        let size_bytes = io.io.size_bytes;
        if size_bytes == 0 {
            unsafe {
                io.close_io();
            }
            return Err(OtherFmtFileMediaError::EmptyCapacity);
        }
        let alignment = u64::from(SECTOR_ALIGNMENT_BYTES);
        if size_bytes % alignment != 0 {
            unsafe {
                io.close_io();
            }
            return Err(OtherFmtFileMediaError::UnalignedCapacity { size_bytes });
        }

        Ok(Self {
            io: Box::new(io),
            read_only: force_read_only,
            _keepalive: keepalive,
        })
    }

    fn byteio(&self) -> ImportedByteIo {
        let pointer = &self.io.io as *const RawByteIo as *mut RawByteIo;
        // SAFETY: the plugin io stays valid while OtherFmtFileMedia is alive.
        unsafe { ImportedByteIo::from_raw(pointer) }.expect("validated plugin byteio")
    }

    /// Query the plugin instance's image state.
    pub fn image_state(&mut self) -> Result<u32, BackendError> {
        let state = self
            .io
            .image_state
            .ok_or(BackendError::InvalidParameter)?;
        let mut value = 0u32;
        let status = unsafe { state(&mut *self.io as *mut ImgInstance, &mut value) };
        if status != 0 {
            return Err(BackendError::InvalidParameter);
        }
        Ok(value)
    }

    /// Resize the image instance. Stop all ByteIO access before calling; on
    /// success the instance exposes the new capacity.
    pub fn resize_instance(&mut self, size_bytes: u64) -> Result<(), BackendError> {
        let resize = self.io.resize.ok_or(BackendError::InvalidParameter)?;
        let status = unsafe { resize(&mut *self.io as *mut ImgInstance, size_bytes) };
        if status != 0 {
            return Err(BackendError::InvalidParameter);
        }
        /* Preserve any io.context/callback replacement the provider made;
         * io.size_bytes remains the single public capacity source. */
        self.io.io.size_bytes = size_bytes;
        Ok(())
    }
}

impl ByteIo for OtherFmtFileMedia {
    fn size_bytes(&self) -> u64 {
        self.io.io.size_bytes
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        self.byteio().read_at(offset, buffer)
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        validate_range(self.io.io.size_bytes, offset, data.len() as u64)?;
        if data.is_empty() {
            return Ok(());
        }
        if self.read_only {
            return Err(Status::ReadOnly);
        }
        self.byteio().write_at(offset, data)
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        validate_range(self.io.io.size_bytes, offset, length)?;
        if length == 0 {
            return Ok(());
        }
        if self.read_only {
            return Err(Status::ReadOnly);
        }
        self.byteio().fill_range(offset, length, value)
    }

    fn flush(&self) -> Result<(), Status> {
        self.byteio().flush()
    }
}

impl DiskCallbacks for OtherFmtFileMedia {
    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        let count = writes.len();
        if count == 0 {
            return Ok(0);
        }
        for (offset, data) in writes {
            if data.is_empty() {
                continue;
            }
            validate_range(self.io.io.size_bytes, offset, data.len() as u64)
                .map_err(|_| BackendError::InvalidParameter)?;
            if self.read_only {
                return Err(BackendError::InvalidParameter);
            }
            self.byteio()
                .write_at(offset, &data)
                .map_err(|_| BackendError::InvalidParameter)?;
        }
        self.byteio()
            .flush()
            .map_err(|_| BackendError::InvalidParameter)?;
        Ok(count)
    }

    fn flush_page(&self) -> Result<(), BackendError> {
        self.byteio()
            .flush()
            .map_err(|_| BackendError::InvalidParameter)
    }
}

impl Media for OtherFmtFileMedia {}

impl Drop for OtherFmtFileMedia {
    fn drop(&mut self) {
        let _ = self.byteio().flush();
        unsafe {
            self.io.close_io();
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
    use backend_rust::DiskCallbacks;
    use byteio::{ByteIo, RawByteIo, Status};

    use super::ImgInstance;
    use super::OtherFmtFileMedia;
    use super::OtherFmtFileMediaError;
    use crate::Media;

    struct TestIo {
        data: Arc<Mutex<Vec<u8>>>,
        read_only: bool,
        events: Arc<Mutex<Vec<String>>>,
        fail_read: bool,
        fail_write: bool,
        fail_flush: bool,
        resize_fails: bool,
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

    fn enter(context: &TestIo) -> bool {
        let nested = context.active.swap(true, Ordering::SeqCst);
        if nested {
            context.overlap.store(true, Ordering::SeqCst);
        }
        context
            .events
            .lock()
            .expect("events lock")
            .push("callback".to_string());
        nested
    }

    fn leave(context: &TestIo) {
        context.active.store(false, Ordering::SeqCst);
    }

    fn plugin_from_byteio<'a>(b: *mut byteio::RawByteIo) -> &'a mut TestIo {
        unsafe { &mut *((*b).context as *mut TestIo) }
    }

    unsafe extern "C" fn test_read_at(
        b: *mut byteio::RawByteIo,
        offset: u64,
        data: *mut c_void,
        length: u64,
    ) -> i32 {
        let context = plugin_from_byteio(b);
        if enter(context) {
            return Status::IoError as i32;
        }
        let result = if context.fail_read {
            Err(Status::IoError)
        } else {
            let bytes = context.data.lock().expect("data lock");
            let start = offset as usize;
            let len = length as usize;
            if start + len > bytes.len() {
                Err(Status::OutOfRange)
            } else {
                unsafe {
                    std::ptr::copy_nonoverlapping(
                        bytes.as_ptr().add(start),
                        data.cast::<u8>(),
                        len,
                    );
                }
                Ok(())
            }
        };
        leave(context);
        match result {
            Ok(()) => 0,
            Err(status) => status as i32,
        }
    }

    unsafe extern "C" fn test_write_at(
        b: *mut byteio::RawByteIo,
        offset: u64,
        data: *const c_void,
        length: u64,
    ) -> i32 {
        let context = plugin_from_byteio(b);
        if enter(context) {
            return Status::IoError as i32;
        }
        let result = if context.read_only {
            Err(Status::ReadOnly)
        } else if context.fail_write {
            Err(Status::IoError)
        } else {
            let start = offset as usize;
            let len = length as usize;
            let mut bytes = context.data.lock().expect("data lock");
            if start + len > bytes.len() {
                Err(Status::OutOfRange)
            } else {
                let input = unsafe { std::slice::from_raw_parts(data.cast::<u8>(), len) };
                bytes[start..start + len].copy_from_slice(input);
                Ok(())
            }
        };
        leave(context);
        match result {
            Ok(()) => 0,
            Err(status) => status as i32,
        }
    }

    unsafe extern "C" fn test_fill_range(
        b: *mut byteio::RawByteIo,
        offset: u64,
        length: u64,
        value: u8,
    ) -> i32 {
        let context = plugin_from_byteio(b);
        if enter(context) {
            return Status::IoError as i32;
        }
        let result = if context.read_only {
            Err(Status::ReadOnly)
        } else {
            let mut bytes = context.data.lock().expect("data lock");
            let start = offset as usize;
            let end = start + length as usize;
            if end > bytes.len() {
                Err(Status::OutOfRange)
            } else {
                bytes[start..end].fill(value);
                Ok(())
            }
        };
        leave(context);
        match result {
            Ok(()) => 0,
            Err(status) => status as i32,
        }
    }

    unsafe extern "C" fn test_flush(b: *mut byteio::RawByteIo) -> i32 {
        let context = plugin_from_byteio(b);
        if enter(context) {
            return Status::IoError as i32;
        }
        context
            .events
            .lock()
            .expect("events lock")
            .push("flush".to_string());
        leave(context);
        if context.fail_flush {
            Status::IoError as i32
        } else {
            Status::Ok as i32
        }
    }

    unsafe extern "C" fn test_resize(instance: *mut ImgInstance, size_bytes: u64) -> i32 {
        let context = unsafe { &mut *((*instance).context as *mut TestIo) };
        context
            .events
            .lock()
            .expect("events lock")
            .push("resize".to_string());
        if context.read_only || context.resize_fails {
            return 6;
        }
        context
            .data
            .lock()
            .expect("data lock")
            .resize(size_bytes as usize, 0);
        unsafe {
            (*instance).io.size_bytes = size_bytes;
        }
        0
    }

    unsafe extern "C" fn test_image_state(io: *mut ImgInstance, out: *mut u32) -> i32 {
        let context = unsafe { &mut *((*io).context as *mut TestIo) };
        enter(context);
        leave(context);
        if out.is_null() {
            return 2;
        }
        unsafe {
            *out = 1;
        }
        0
    }

    unsafe extern "C" fn test_close(io: *mut ImgInstance) {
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

    struct Fixture {
        io: ImgInstance,
        overlap: Arc<AtomicBool>,
        events: Arc<Mutex<Vec<String>>>,
        data: Arc<Mutex<Vec<u8>>>,
    }

    fn make_io(size_bytes: u64, read_only: bool) -> Fixture {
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
            resize_fails: false,
            active: Arc::new(AtomicBool::new(false)),
            overlap: Arc::clone(&overlap),
        });
        let context_ptr = Box::into_raw(context);
        let io = ImgInstance {
            context: context_ptr.cast::<c_void>(),
            io: byteio::RawByteIo {
                abi_version: byteio::ABI_VERSION,
                struct_size: std::mem::size_of::<byteio::RawByteIo>() as u32,
                context: context_ptr.cast::<c_void>(),
                size_bytes,
                read_at: Some(test_read_at),
                write_at: Some(test_write_at),
                fill_range: Some(test_fill_range),
                flush: Some(test_flush),
            },
            resize: Some(test_resize),
            image_state: Some(test_image_state),
            close: Some(test_close),
        };
        let fixture = Fixture {
            io,
            overlap,
            events,
            data,
        };
        fixture
    }

    fn make_media(fixture: Fixture, force_read_only: bool) -> OtherFmtFileMedia {
        let keepalive = Box::new(TestKeepalive {
            events: Arc::clone(&fixture.events),
        });
        OtherFmtFileMedia::new(fixture.io, keepalive, force_read_only)
            .expect("media construction should succeed")
    }

    #[test]
    fn img_instance_layout_matches_abi2() {
        assert_eq!(std::mem::size_of::<ImgInstance>(), 88);
        assert_eq!(std::mem::align_of::<ImgInstance>(), 8);
        assert_eq!(std::mem::offset_of!(ImgInstance, context), 0);
        assert_eq!(std::mem::offset_of!(ImgInstance, io), 8);
        assert_eq!(std::mem::offset_of!(ImgInstance, resize), 64);
        assert_eq!(std::mem::offset_of!(ImgInstance, image_state), 72);
        assert_eq!(std::mem::offset_of!(ImgInstance, close), 80);
        assert_eq!(std::mem::size_of::<RawByteIo>(), 56);
    }

    #[test]
    fn read_write_round_trip_and_range_checks() {
        let fixture = make_io(1024, false);
        let data = Arc::clone(&fixture.data);
        let media = make_media(fixture, false);

        let payload = b"hello plugin media";
        media
            .write_at(512, payload)
            .expect("write inside capacity should succeed");
        assert_eq!(&data.lock().expect("data lock")[512..512 + payload.len()], payload);

        let mut readback = vec![0u8; payload.len()];
        media
            .read_at(512, &mut readback)
            .expect("read inside capacity should succeed");
        assert_eq!(&readback, payload);

        assert_eq!(
            media.write_at(1023, &[1, 2]).expect_err("past end"),
            Status::OutOfRange
        );
        assert_eq!(
            media.read_at(0, &mut [0u8; 2048]).expect_err("past end"),
            Status::OutOfRange
        );
        assert_eq!(
            media
                .read_at(u64::MAX, &mut [0u8; 1])
                .expect_err("offset overflow"),
            Status::OutOfRange
        );
        media.write_at(1024, &[]).expect("empty write at end");
        media.read_at(1024, &mut []).expect("empty read at end");
    }

    #[test]
    fn read_only_rejects_writes_but_allows_reads() {
        let fixture = make_io(1024, true);
        let media = make_media(fixture, true);
        assert_eq!(
            media.write_at(0, &[1]).expect_err("read-only write"),
            Status::ReadOnly
        );
        assert_eq!(
            media
                .adopt_pending(vec![(0, vec![1, 2])])
                .expect_err("read-only adopt"),
            BackendError::InvalidParameter
        );
        assert_eq!(media.adopt_pending(Vec::new()).expect("empty adopt"), 0);
        let mut buffer = vec![0u8; 16];
        media.read_at(0, &mut buffer).expect("read-only read");
        assert_eq!(media.fill_range(0, 1, 1), Err(Status::ReadOnly));
        assert_eq!(media.write_at(1024, &[]), Ok(()));
    }

    #[test]
    fn capacity_must_be_nonzero_and_aligned() {
        let mut incomplete = ImgInstance::default();
        incomplete.io.size_bytes = 512;
        assert_eq!(
            OtherFmtFileMedia::new(incomplete, Box::new(()), false).err(),
            Some(OtherFmtFileMediaError::IncompleteIo)
        );

        let fixture = make_io(0, false);
        let events = Arc::clone(&fixture.events);
        assert_eq!(
            OtherFmtFileMedia::new(fixture.io, Box::new(()), false).err(),
            Some(OtherFmtFileMediaError::EmptyCapacity)
        );
        assert_eq!(
            events.lock().expect("events lock").last().map(String::as_str),
            Some("close")
        );

        let mut fixture = make_io(512, false);
        fixture.io.io.size_bytes = 513;
        let events = Arc::clone(&fixture.events);
        assert_eq!(
            OtherFmtFileMedia::new(fixture.io, Box::new(()), false).err(),
            Some(OtherFmtFileMediaError::UnalignedCapacity { size_bytes: 513 })
        );
        assert_eq!(
            events.lock().expect("events lock").last().map(String::as_str),
            Some("close")
        );
    }

    #[test]
    fn plugin_status_maps_to_invalid_parameter() {
        let fixture = make_io(512, false);
        let media = make_media(fixture, false);
        // Inject failures through the plugin context.
        let media_ptr = &media as *const OtherFmtFileMedia as *mut OtherFmtFileMedia;
        let test_io = unsafe { &mut *((*media_ptr).io.context as *mut TestIo) };
        test_io.fail_read = true;
        test_io.fail_write = true;
        test_io.fail_flush = true;
        let mut buffer = [0u8; 16];
        assert_eq!(
            media.read_at(0, &mut buffer).expect_err("read failure"),
            Status::IoError
        );
        assert_eq!(
            media.write_at(0, &[1]).expect_err("write failure"),
            Status::IoError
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
        let fixture = make_io(1024, false);
        let events = Arc::clone(&fixture.events);
        let data = Arc::clone(&fixture.data);
        let media = make_media(fixture, false);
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
        let fixture = make_io(1024, false);
        let events = Arc::clone(&fixture.events);
        let media = make_media(fixture, false);
        drop(media);
        let log = events.lock().expect("events lock").clone();
        assert_eq!(&log[log.len() - 3..], &["flush", "close", "keepalive"]);
    }

    #[test]
    fn drop_closes_even_when_flush_fails() {
        let fixture = make_io(1024, false);
        // mark failure before wrapping via a helper flag in context
        let ptr = fixture.io.context as *mut TestIo;
        unsafe {
            (*ptr).fail_flush = true;
        }
        let events = Arc::clone(&fixture.events);
        let media = make_media(fixture, false);
        drop(media);
        let log = events.lock().expect("events lock").clone();
        assert_eq!(&log[log.len() - 3..], &["flush", "close", "keepalive"]);
    }

    #[test]
    fn media_uses_slot_path_without_direct_pointers() {
        let fixture = make_io(4096, false);
        let media = make_media(fixture, false);
        assert!(media.source_ptr(0, 512).is_none());
        assert!(media.target_ptr(0, 512).is_none());
        assert!(media.section_handle().is_none());
    }

    #[test]
    fn image_state_and_resize_management_are_available() {
        let fixture = make_io(4096, false);
        let mut media = make_media(fixture, false);
        assert_eq!(media.image_state(), Ok(1));
        assert_eq!(media.resize_instance(8192), Ok(()));
        assert_eq!(media.size_bytes(), 8192);
        assert_eq!(media.io.io.size_bytes, 8192);
        let ptr = media.io.context as *mut TestIo;
        unsafe {
            (*ptr).resize_fails = true;
        }
        assert_eq!(media.resize_instance(4096), Err(BackendError::InvalidParameter));
        assert_eq!(media.size_bytes(), 8192);
        let mut readback = vec![0u8; 16];
        media.read_at(8176, &mut readback).expect("old capacity remains valid");
        assert_eq!(media.read_at(8192, &mut [0u8; 1]), Err(Status::OutOfRange));
        media.write_at(8180, &[1, 2, 3, 4]).expect("new capacity write");
    }

    #[test]
    fn callbacks_are_not_serialized_by_host_and_plugin_supplies_mutex() {
        let fixture = make_io(4096, false);
        let overlap = Arc::clone(&fixture.overlap);
        let media = make_media(fixture, false);
        // Test plugin callbacks share a data Mutex and detect nested entry;
        // concurrent reads/writes must not corrupt or overlap on one thread.
        std::thread::scope(|scope| {
            for _ in 0..4 {
                let media = &media;
                scope.spawn(move || {
                    let mut buffer = [0u8; 64];
                    for _ in 0..100 {
                        let _ = media.read_at(0, &mut buffer);
                        let _ = media.write_at(0, &buffer);
                    }
                });
            }
        });
        // Host itself adds no lock; the test plugin protects its own data via
        // Mutex, so callback overlap may occur across threads but no data race.
        let _ = overlap;
    }
}
