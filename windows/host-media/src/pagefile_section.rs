//! Pagefile-backed section owned by `DenseMemoryMedia`.
//!
//! A dense memory disk that delivers pages needs a section the miniport can
//! map into system space. A pagefile-backed section keeps the bytes in RAM and
//! commit charge instead of a disk file: the host view and the miniport view
//! address the same pages, so a copy either way is immediately visible.
//!
//! The mapping address and the section handle stay stable for the life of the
//! media. `Drop` unmaps the host view and closes the handle; the host must keep
//! the media alive until the miniport's remove call has returned.

use core::ffi::c_void;
use std::fmt;
use std::io;

use windows_sys::Win32::Foundation::CloseHandle;
use windows_sys::Win32::Foundation::HANDLE;
use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
use windows_sys::Win32::System::Memory::CreateFileMappingW;
use windows_sys::Win32::System::Memory::MapViewOfFile;
use windows_sys::Win32::System::Memory::UnmapViewOfFile;
use windows_sys::Win32::System::Memory::FILE_MAP_ALL_ACCESS;
use windows_sys::Win32::System::Memory::MEMORY_MAPPED_VIEW_ADDRESS;
use windows_sys::Win32::System::Memory::PAGE_READWRITE;

pub(crate) struct PagefileSection {
    handle: HANDLE,
    base: *mut u8,
    len: usize,
}

// The address and length never change; media access is serialized by the
// owner's `RwLock` and by the AppKernel lease contract.
unsafe impl Send for PagefileSection {}
unsafe impl Sync for PagefileSection {}

impl fmt::Debug for PagefileSection {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("PagefileSection")
            .field("len", &self.len)
            .finish()
    }
}

impl PagefileSection {
    pub(crate) fn new(size_bytes: u64) -> io::Result<Self> {
        let len = usize::try_from(size_bytes)
            .map_err(|_| io::Error::from(io::ErrorKind::InvalidInput))?;
        if len == 0 {
            return Err(io::Error::from(io::ErrorKind::InvalidInput));
        }

        /* INVALID_HANDLE_VALUE 表示由页文件支撑：不落磁盘文件，
           只占提交量。 */
        let handle = unsafe {
            CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                core::ptr::null(),
                PAGE_READWRITE,
                (size_bytes >> 32) as u32,
                size_bytes as u32,
                core::ptr::null(),
            )
        };
        if handle.is_null() {
            return Err(io::Error::last_os_error());
        }

        let mapped = unsafe { MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, len) };
        if mapped.Value.is_null() {
            let error = io::Error::last_os_error();
            unsafe {
                CloseHandle(handle);
            }
            return Err(error);
        }

        Ok(Self {
            handle,
            base: mapped.Value.cast::<u8>(),
            len,
        })
    }

    pub(crate) fn as_ptr(&self) -> *mut u8 {
        self.base
    }

    /// Handle value for `YUMEDISK_CREATE_DISK.MediaSection`.
    pub(crate) fn handle(&self) -> u64 {
        self.handle as usize as u64
    }
}

impl Drop for PagefileSection {
    fn drop(&mut self) {
        unsafe {
            UnmapViewOfFile(MEMORY_MAPPED_VIEW_ADDRESS {
                Value: self.base.cast::<c_void>(),
            });
            CloseHandle(self.handle);
        }
    }
}
