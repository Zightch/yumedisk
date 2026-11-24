//! File-backed mapping owned by `RawFileMedia`.
//!
//! The mapping address and the section handle stay stable for the life of the
//! media. The SCSI miniport maps the same section for small images; the host
//! uses its view for `read_locked` / `write_locked` and the direct pointer
//! callbacks.

use core::ffi::c_void;
use std::fs::File;
use std::io;
use std::os::windows::io::AsRawHandle;

use windows_sys::Win32::Foundation::CloseHandle;
use windows_sys::Win32::Foundation::HANDLE;
use windows_sys::Win32::System::Memory::CreateFileMappingW;
use windows_sys::Win32::System::Memory::FlushViewOfFile;
use windows_sys::Win32::System::Memory::MapViewOfFile;
use windows_sys::Win32::System::Memory::UnmapViewOfFile;
use windows_sys::Win32::System::Memory::FILE_MAP_ALL_ACCESS;
use windows_sys::Win32::System::Memory::FILE_MAP_READ;
use windows_sys::Win32::System::Memory::MEMORY_MAPPED_VIEW_ADDRESS;
use windows_sys::Win32::System::Memory::PAGE_READONLY;
use windows_sys::Win32::System::Memory::PAGE_READWRITE;

#[derive(Debug)]
pub(crate) struct FileMapping {
    handle: HANDLE,
    base: *mut u8,
    len: usize,
}

// The address and length never change; media access is governed by the
// AppKernel lease/serialization contract.
unsafe impl Send for FileMapping {}
unsafe impl Sync for FileMapping {}

impl FileMapping {
    pub(crate) fn new(file: &File, size_bytes: u64, writable: bool) -> io::Result<Self> {
        let len = usize::try_from(size_bytes)
            .map_err(|_| io::Error::from(io::ErrorKind::InvalidInput))?;
        if len == 0 {
            return Err(io::Error::from(io::ErrorKind::InvalidInput));
        }

        let protect = if writable {
            PAGE_READWRITE
        } else {
            PAGE_READONLY
        };
        let access = if writable {
            FILE_MAP_ALL_ACCESS
        } else {
            FILE_MAP_READ
        };
        let handle = unsafe {
            CreateFileMappingW(
                file.as_raw_handle() as HANDLE,
                core::ptr::null(),
                protect,
                (size_bytes >> 32) as u32,
                size_bytes as u32,
                core::ptr::null(),
            )
        };
        if handle.is_null() {
            return Err(io::Error::last_os_error());
        }

        let mapped = unsafe { MapViewOfFile(handle, access, 0, 0, len) };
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

    pub(crate) fn handle(&self) -> u64 {
        self.handle as usize as u64
    }

    /// Writes dirty mapped pages back through the file system. Direct SRB
    /// delivery bypasses `write_locked`, so the media calls this at eject and
    /// drop time to make those writes durable.
    pub(crate) fn flush(&self) -> io::Result<()> {
        if unsafe { FlushViewOfFile(self.base.cast::<c_void>(), self.len) } == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }
}

impl Drop for FileMapping {
    fn drop(&mut self) {
        unsafe {
            UnmapViewOfFile(MEMORY_MAPPED_VIEW_ADDRESS {
                Value: self.base.cast::<c_void>(),
            });
            CloseHandle(self.handle);
        }
    }
}
