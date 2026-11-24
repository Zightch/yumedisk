//! Pagefile-backed shared memory that a dense memory media can hand to the
//! miniport. The mapping stays at a fixed address for the life of the object;
//! `handle` is the section handle the create-disk call passes down, where the
//! KMDF resolves it and the miniport maps the same pages into system space.

use core::ffi::c_void;
use std::fs::File;
use std::io;
use std::os::windows::io::AsRawHandle;

use windows_sys::Win32::Foundation::CloseHandle;
use windows_sys::Win32::Foundation::HANDLE;
use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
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
pub struct SharedMemory {
    handle: HANDLE,
    base: *mut u8,
    len: usize,
}

// The mapping address and length never change, and every access goes through
// the owner's lock or the miniport's lease contract.
unsafe impl Send for SharedMemory {}
unsafe impl Sync for SharedMemory {}

impl SharedMemory {
    pub fn new(size_bytes: u64) -> io::Result<Self> {
        let len = usize::try_from(size_bytes)
            .map_err(|_| io::Error::from(io::ErrorKind::InvalidInput))?;
        if len == 0 {
            return Err(io::Error::from(io::ErrorKind::InvalidInput));
        }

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

    /// Maps an existing file as a section. The section handle is what the
    /// miniport maps for direct page delivery; the returned view is the host's
    /// own mapping of the same pages. `size_bytes` must not exceed the file
    /// length unless the file was opened writable and already extended.
    pub fn from_file(file: &File, size_bytes: u64, writable: bool) -> io::Result<Self> {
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

    /// Writes dirty mapped pages back through the file system. Direct SRB
    /// delivery bypasses `write_locked`, so the media calls this at eject and
    /// drop time to make those writes durable.
    pub fn flush(&self) -> io::Result<()> {
        if unsafe { FlushViewOfFile(self.base.cast::<c_void>(), self.len) } == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    pub fn as_ptr(&self) -> *mut u8 {
        self.base
    }

    /// Handle value for `YUMEDISK_CREATE_DISK.MediaSection`. Zero means the
    /// media cannot be reached from the miniport.
    pub fn handle(&self) -> u64 {
        self.handle as usize as u64
    }
}

impl Drop for SharedMemory {
    fn drop(&mut self) {
        unsafe {
            UnmapViewOfFile(MEMORY_MAPPED_VIEW_ADDRESS {
                Value: self.base.cast::<c_void>(),
            });
            CloseHandle(self.handle);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::SharedMemory;

    #[test]
    fn shared_memory_is_zero_filled_and_addressable() {
        let memory = SharedMemory::new(8192).expect("shared memory should be created");
        assert_eq!(memory.len(), 8192);
        assert_ne!(memory.handle(), 0);

        unsafe {
            let base = memory.as_ptr();
            assert_eq!(*base, 0);
            assert_eq!(*base.add(8191), 0);
            *base.add(4096) = 0x5A;
            assert_eq!(*base.add(4096), 0x5A);
        }
    }
}
