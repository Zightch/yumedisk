//! ByteIO standard binding: versioned C ABI, Rust trait and export/import bridge.

use std::ffi::c_void;
use std::panic::{AssertUnwindSafe, catch_unwind};

mod ranges;
pub use ranges::RangeLock;

pub const ABI_VERSION: u32 = 1;

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Status {
    Ok = 0,
    InvalidArgument = 1,
    OutOfRange = 2,
    ReadOnly = 3,
    IoError = 4,
    Unsupported = 5,
    InvalidState = 6,
}

impl Status {
    pub fn from_raw(raw: i32) -> Self {
        match raw {
            0 => Self::Ok,
            1 => Self::InvalidArgument,
            2 => Self::OutOfRange,
            3 => Self::ReadOnly,
            4 => Self::IoError,
            5 => Self::Unsupported,
            6 => Self::InvalidState,
            _ => Self::IoError,
        }
    }
}

impl std::fmt::Display for Status {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{self:?}")
    }
}

impl std::error::Error for Status {}

/// Validate `offset <= size` then `length <= size - offset` without wrap.
pub fn validate_range(size_bytes: u64, offset: u64, length: u64) -> Result<(), Status> {
    if offset > size_bytes || length > size_bytes - offset {
        return Err(Status::OutOfRange);
    }
    Ok(())
}

/// Safe Rust surface used inside Rust components only.
///
/// The trait requires `Send + Sync` because the ByteIO contract permits
/// concurrent calls on one object; an implementation that is not internally
/// safe for concurrent calls must not implement this trait without wrapping
/// its own lock.
pub trait ByteIo: Send + Sync + 'static {
    fn size_bytes(&self) -> u64;
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status>;
    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status>;
    /// Coordinate the entire range with concurrent reads and writes, even if
    /// the underlying storage accepts only smaller requests.
    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status>;
    /// Return `Ok(())` only for the boundary this provider can actually confirm.
    fn flush(&self) -> Result<(), Status> {
        Err(Status::Unsupported)
    }
}

/// Use inside the provider's whole-request critical section. The caller checks
/// capacity and permissions first; `write` must not reacquire the same guard.
pub fn fill_chunks(
    mut offset: u64,
    mut length: u64,
    value: u8,
    mut write: impl FnMut(u64, &[u8]) -> Result<(), Status>,
) -> Result<(), Status> {
    validate_range(u64::MAX, offset, length)?;
    let chunk = vec![value; length.min(64 * 1024) as usize];
    while length != 0 {
        let n = length.min(chunk.len() as u64);
        write(offset, &chunk[..n as usize])?;
        length -= n;
        offset += n;
    }
    Ok(())
}

pub type ReadFn = unsafe extern "C" fn(*mut RawByteIo, u64, *mut c_void, u64) -> i32;
pub type WriteFn = unsafe extern "C" fn(*mut RawByteIo, u64, *const c_void, u64) -> i32;
pub type FillFn = unsafe extern "C" fn(*mut RawByteIo, u64, u64, u8) -> i32;
pub type FlushFn = unsafe extern "C" fn(*mut RawByteIo) -> i32;

/// C layout mirroring `struct byteio` in `include/byteio.h`.
#[repr(C)]
pub struct RawByteIo {
    pub abi_version: u32,
    pub struct_size: u32,
    pub context: *mut c_void,
    pub size_bytes: u64,
    pub read_at: Option<ReadFn>,
    pub write_at: Option<WriteFn>,
    pub fill_range: Option<FillFn>,
    pub flush: Option<FlushFn>,
}

const _: () = {
    assert!(std::mem::size_of::<RawByteIo>() == 56);
    assert!(std::mem::offset_of!(RawByteIo, abi_version) == 0);
    assert!(std::mem::offset_of!(RawByteIo, struct_size) == 4);
    assert!(std::mem::offset_of!(RawByteIo, context) == 8);
    assert!(std::mem::offset_of!(RawByteIo, size_bytes) == 16);
    assert!(std::mem::offset_of!(RawByteIo, read_at) == 24);
    assert!(std::mem::offset_of!(RawByteIo, write_at) == 32);
    assert!(std::mem::offset_of!(RawByteIo, fill_range) == 40);
    assert!(std::mem::offset_of!(RawByteIo, flush) == 48);
};

/// Validate an imported descriptor before any callback is called.
///
/// # Safety
/// `raw` must point to readable memory of at least `RawByteIo` size, or be null.
pub unsafe fn validate_raw(raw: *const RawByteIo) -> Result<(), Status> {
    if raw.is_null() {
        return Err(Status::InvalidArgument);
    }
    let raw = unsafe { &*raw };
    if raw.abi_version != ABI_VERSION
        || raw.struct_size != std::mem::size_of::<RawByteIo>() as u32
        || raw.read_at.is_none()
        || raw.write_at.is_none()
        || raw.fill_range.is_none()
        || raw.flush.is_none()
    {
        return Err(Status::InvalidArgument);
    }
    Ok(())
}

/// A borrowed view of a foreign `byteio`.
///
/// Copies of the descriptor never extend the provider's lifetime. The caller
/// must stop using this view before destroying the provider instance/module.
pub struct ImportedByteIo {
    raw: *mut RawByteIo,
    _descriptor: Option<Box<RawByteIo>>,
}

// SAFETY: the ByteIO contract requires providers to accept concurrent calls
// on one object and the wrapper never mutates the shared descriptor.
unsafe impl Send for ImportedByteIo {}
unsafe impl Sync for ImportedByteIo {}

impl ImportedByteIo {
    /// Validate and wrap a provider descriptor. Does not take ownership.
    ///
    /// # Safety
    /// `raw` must stay valid until this value and every copy are dropped and
    /// no further calls are made.
    pub unsafe fn from_raw(raw: *mut RawByteIo) -> Result<Self, Status> {
        unsafe { validate_raw(raw)? };
        Ok(Self {
            raw,
            _descriptor: None,
        })
    }

    /// Copy a temporary descriptor, borrowing only the provider and module.
    ///
    /// # Safety
    /// `raw` must be readable for this call. Its provider must accept descriptor
    /// copies and remain alive until all uses of this view have ended.
    pub unsafe fn copy_from(raw: *const RawByteIo) -> Result<Self, Status> {
        unsafe { validate_raw(raw)? };
        let mut owned = Box::new(unsafe { raw.read() });
        Ok(Self {
            raw: &raw mut *owned,
            _descriptor: Some(owned),
        })
    }

    pub fn as_ptr(&self) -> *mut RawByteIo {
        self.raw
    }
}

impl ByteIo for ImportedByteIo {
    fn size_bytes(&self) -> u64 {
        // SAFETY: validated at construction and provider lifetime is caller-owned.
        unsafe { (*self.raw).size_bytes }
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        let length = buffer.len() as u64;
        validate_range(self.size_bytes(), offset, length)?;
        if length == 0 {
            return Ok(());
        }
        let raw = unsafe { &*self.raw };
        let data = buffer.as_mut_ptr().cast();
        // SAFETY: descriptor validated; non-empty Rust slice pointer is valid.
        let status = unsafe { (raw.read_at.unwrap())(self.raw, offset, data, length) };
        match Status::from_raw(status) {
            Status::Ok => Ok(()),
            other => Err(other),
        }
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        let length = data.len() as u64;
        validate_range(self.size_bytes(), offset, length)?;
        if length == 0 {
            return Ok(());
        }
        let raw = unsafe { &*self.raw };
        let ptr = data.as_ptr().cast();
        let status = unsafe { (raw.write_at.unwrap())(self.raw, offset, ptr, length) };
        match Status::from_raw(status) {
            Status::Ok => Ok(()),
            other => Err(other),
        }
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        validate_range(self.size_bytes(), offset, length)?;
        if length == 0 {
            return Ok(());
        }
        let raw = unsafe { &*self.raw };
        let status = unsafe { (raw.fill_range.unwrap())(self.raw, offset, length, value) };
        match Status::from_raw(status) {
            Status::Ok => Ok(()),
            other => Err(other),
        }
    }

    fn flush(&self) -> Result<(), Status> {
        let raw = unsafe { &*self.raw };
        let status = unsafe { (raw.flush.unwrap())(self.raw) };
        match Status::from_raw(status) {
            Status::Ok => Ok(()),
            other => Err(other),
        }
    }
}

struct ExportContext {
    backend: std::sync::Arc<dyn ByteIo>,
}

unsafe fn export_context<'a>(io: *mut RawByteIo) -> Option<&'a ExportContext> {
    if io.is_null() {
        return None;
    }
    let io = unsafe { &*io };
    if io.abi_version != ABI_VERSION || io.struct_size != std::mem::size_of::<RawByteIo>() as u32 {
        return None;
    }
    if io.context.is_null() {
        return None;
    }
    Some(unsafe { &*(io.context as *const ExportContext) })
}

unsafe extern "C" fn export_read(
    io: *mut RawByteIo,
    offset: u64,
    data: *mut c_void,
    length: u64,
) -> i32 {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let Some(context) = (unsafe { export_context(io) }) else {
            return Status::InvalidArgument;
        };
        let size = context.backend.size_bytes();
        if let Err(status) = validate_range(size, offset, length) {
            return status;
        }
        if length == 0 {
            return Status::Ok;
        }
        if data.is_null() {
            return Status::InvalidArgument;
        }
        let Ok(len) = isize::try_from(length) else {
            return Status::OutOfRange;
        };
        // SAFETY: caller provides a writable buffer of `length` bytes for the call.
        let buffer = unsafe { std::slice::from_raw_parts_mut(data.cast::<u8>(), len as usize) };
        match context.backend.read_at(offset, buffer) {
            Ok(()) => Status::Ok,
            Err(status) => status,
        }
    }));
    result.map_or(Status::IoError as i32, |status| status as i32)
}

unsafe extern "C" fn export_write(
    io: *mut RawByteIo,
    offset: u64,
    data: *const c_void,
    length: u64,
) -> i32 {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let Some(context) = (unsafe { export_context(io) }) else {
            return Status::InvalidArgument;
        };
        let size = context.backend.size_bytes();
        if let Err(status) = validate_range(size, offset, length) {
            return status;
        }
        if length == 0 {
            return Status::Ok;
        }
        if data.is_null() {
            return Status::InvalidArgument;
        }
        let Ok(len) = isize::try_from(length) else {
            return Status::OutOfRange;
        };
        // SAFETY: caller provides a readable buffer of `length` bytes for the call.
        let buffer = unsafe { std::slice::from_raw_parts(data.cast::<u8>(), len as usize) };
        match context.backend.write_at(offset, buffer) {
            Ok(()) => Status::Ok,
            Err(status) => status,
        }
    }));
    result.map_or(Status::IoError as i32, |status| status as i32)
}

unsafe extern "C" fn export_fill(io: *mut RawByteIo, offset: u64, length: u64, value: u8) -> i32 {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let Some(context) = (unsafe { export_context(io) }) else {
            return Status::InvalidArgument;
        };
        let size = context.backend.size_bytes();
        if let Err(status) = validate_range(size, offset, length) {
            return status;
        }
        if length == 0 {
            return Status::Ok;
        }
        match context.backend.fill_range(offset, length, value) {
            Ok(()) => Status::Ok,
            Err(status) => status,
        }
    }));
    result.map_or(Status::IoError as i32, |status| status as i32)
}

unsafe extern "C" fn export_flush(io: *mut RawByteIo) -> i32 {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let Some(context) = (unsafe { export_context(io) }) else {
            return Status::InvalidArgument;
        };
        match context.backend.flush() {
            Ok(()) => Status::Ok,
            Err(status) => status,
        }
    }));
    result.map_or(Status::IoError as i32, |status| status as i32)
}

/// Export a Rust-provider object as a C `byteio` descriptor.
///
/// The returned pointer is owned by the provider component entry, not by
/// consumers. Release with [`release_byteio`] only after all calls stopped.
pub fn export_byteio(backend: std::sync::Arc<dyn ByteIo>) -> *mut RawByteIo {
    let size_bytes = backend.size_bytes();
    let context = Box::into_raw(Box::new(ExportContext { backend })).cast::<c_void>();
    Box::into_raw(Box::new(RawByteIo {
        abi_version: ABI_VERSION,
        struct_size: std::mem::size_of::<RawByteIo>() as u32,
        context,
        size_bytes,
        read_at: Some(export_read),
        write_at: Some(export_write),
        fill_range: Some(export_fill),
        flush: Some(export_flush),
    }))
}

/// Release a descriptor created by [`export_byteio`].
///
/// # Safety
/// No calls or copies may be used after this call; invoking it twice is invalid.
pub unsafe fn release_byteio(ptr: *mut RawByteIo) {
    if ptr.is_null() {
        return;
    }
    let raw = unsafe { Box::from_raw(ptr) };
    if raw.abi_version != ABI_VERSION || raw.struct_size != std::mem::size_of::<RawByteIo>() as u32
    {
        // Do not free unknown memory; the pointer did not come from this layout.
        std::mem::forget(raw);
        return;
    }
    if !raw.context.is_null() {
        drop(unsafe { Box::from_raw(raw.context as *mut ExportContext) });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::{Arc, Mutex};

    struct Memory {
        data: Mutex<Vec<u8>>,
        read_only: bool,
        panic: bool,
        fail_flush: bool,
        flushes: Mutex<usize>,
    }

    impl Memory {
        fn new(size: usize, read_only: bool) -> Arc<Self> {
            Arc::new(Self {
                data: Mutex::new(vec![0; size]),
                read_only,
                panic: false,
                fail_flush: false,
                flushes: Mutex::new(0),
            })
        }
    }

    impl ByteIo for Memory {
        fn size_bytes(&self) -> u64 {
            self.data.lock().unwrap().len() as u64
        }
        fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
            if self.panic {
                panic!("injected panic");
            }
            validate_range(self.size_bytes(), offset, buffer.len() as u64)?;
            let data = self.data.lock().unwrap();
            let start = offset as usize;
            buffer.copy_from_slice(&data[start..start + buffer.len()]);
            Ok(())
        }
        fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
            validate_range(self.size_bytes(), offset, data.len() as u64)?;
            if self.read_only {
                return Err(Status::ReadOnly);
            }
            let mut bytes = self.data.lock().unwrap();
            let start = offset as usize;
            bytes[start..start + data.len()].copy_from_slice(data);
            Ok(())
        }
        fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
            validate_range(self.size_bytes(), offset, length)?;
            if self.read_only {
                return Err(Status::ReadOnly);
            }
            let mut bytes = self.data.lock().unwrap();
            bytes[offset as usize..(offset + length) as usize].fill(value);
            Ok(())
        }
        fn flush(&self) -> Result<(), Status> {
            *self.flushes.lock().unwrap() += 1;
            if self.fail_flush {
                Err(Status::IoError)
            } else {
                Ok(())
            }
        }
    }

    #[test]
    fn exported_round_trip_and_errors() {
        let mem = Memory::new(32, false);
        let raw = export_byteio(mem.clone());
        let imported = unsafe { ImportedByteIo::from_raw(raw) }.unwrap();
        assert_eq!(imported.size_bytes(), 32);
        imported.write_at(3, b"hello").unwrap();
        let mut readback = [0u8; 5];
        imported.read_at(3, &mut readback).unwrap();
        assert_eq!(&readback, b"hello");
        imported.fill_range(1, 3, 0xAA).unwrap();
        assert_eq!(imported.flush(), Ok(()));
        assert_eq!(imported.write_at(33, b"x"), Err(Status::OutOfRange));
        assert_eq!(
            imported.read_at(u64::MAX, &mut [0u8; 1]),
            Err(Status::OutOfRange)
        );
        let mut empty = [];
        assert_eq!(imported.read_at(32, &mut empty), Ok(()));
        assert_eq!(imported.write_at(32, &[]), Ok(()));
        assert_eq!(imported.fill_range(32, 0, 7), Ok(()));
        unsafe { release_byteio(raw) };
    }

    #[test]
    fn read_only_zero_length_is_ok() {
        let raw = export_byteio(Memory::new(16, true));
        let imported = unsafe { ImportedByteIo::from_raw(raw) }.unwrap();
        assert_eq!(imported.write_at(0, &[]), Ok(()));
        assert_eq!(imported.fill_range(16, 0, 1), Ok(()));
        assert_eq!(imported.write_at(0, b"x"), Err(Status::ReadOnly));
        assert_eq!(imported.write_at(17, &[]), Err(Status::OutOfRange));
        unsafe { release_byteio(raw) };
    }

    #[test]
    fn panic_and_flush_failure_do_not_report_success() {
        let mem = Arc::new(Memory {
            data: Mutex::new(vec![0; 16]),
            read_only: false,
            panic: true,
            fail_flush: true,
            flushes: Mutex::new(0),
        });
        let raw = export_byteio(mem);
        let imported = unsafe { ImportedByteIo::from_raw(raw) }.unwrap();
        let mut buf = [0u8; 4];
        assert_eq!(imported.read_at(0, &mut buf), Err(Status::IoError));
        assert_eq!(imported.flush(), Err(Status::IoError));
        unsafe { release_byteio(raw) };
    }

    #[test]
    fn invalid_header_is_rejected_without_callback() {
        let mem = Memory::new(8, false);
        let raw = export_byteio(mem);
        unsafe {
            (*raw).abi_version = 99;
            assert_eq!(validate_raw(raw), Err(Status::InvalidArgument));
            assert!(ImportedByteIo::from_raw(raw).is_err());
            (*raw).abi_version = ABI_VERSION;
        }
        unsafe { release_byteio(raw) };
    }

    #[test]
    fn concurrent_export_is_serialized_and_visible() {
        let raw = export_byteio(Memory::new(4096, false));
        let imported = Arc::new(unsafe { ImportedByteIo::from_raw(raw) }.unwrap());
        let done = Arc::new(AtomicBool::new(false));
        std::thread::scope(|scope| {
            for worker in 0..4u8 {
                let imported = Arc::clone(&imported);
                scope.spawn(move || {
                    for i in 0..100u64 {
                        let offset = worker as u64 * 256 + (i % 8) * 8;
                        let payload = [worker + 1; 8];
                        imported.write_at(offset, &payload).unwrap();
                        let mut got = [0u8; 8];
                        imported.read_at(offset, &mut got).unwrap();
                        assert_eq!(got, payload);
                    }
                });
            }
        });
        done.store(true, Ordering::SeqCst);
        unsafe { release_byteio(raw) };
    }

    #[test]
    fn chunked_fill_checks_the_whole_range_before_writing() {
        struct WriteOnly(std::sync::atomic::AtomicU64);
        impl ByteIo for WriteOnly {
            fn size_bytes(&self) -> u64 {
                65537
            }
            fn read_at(&self, _: u64, _: &mut [u8]) -> Result<(), Status> {
                unreachable!()
            }
            fn write_at(&self, _: u64, data: &[u8]) -> Result<(), Status> {
                assert!(data.iter().all(|&b| b == 9));
                self.0
                    .fetch_add(data.len() as u64, std::sync::atomic::Ordering::Relaxed);
                Ok(())
            }
            fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
                validate_range(self.size_bytes(), offset, length)?;
                fill_chunks(offset, length, value, |o, bytes| self.write_at(o, bytes))
            }
        }
        let io = WriteOnly(Default::default());
        assert_eq!(io.flush(), Err(Status::Unsupported));
        assert_eq!(io.fill_range(1, 65537, 9), Err(Status::OutOfRange));
        assert_eq!(io.fill_range(u64::MAX, 0, 9), Err(Status::OutOfRange));
        io.fill_range(0, 65537, 9).unwrap();
        assert_eq!(io.0.into_inner(), 65537);
        let mut calls = 0;
        let result = fill_chunks(1, 150000, 0, |offset, data| {
            assert_eq!(offset, 1 + calls * 65536);
            assert_eq!(data.len(), 65536);
            calls += 1;
            if calls == 2 {
                Err(Status::IoError)
            } else {
                Ok(())
            }
        });
        assert_eq!(result, Err(Status::IoError));
        assert_eq!(calls, 2);
    }
}
