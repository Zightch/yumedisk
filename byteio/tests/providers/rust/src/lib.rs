use std::sync::{Arc, Mutex};

use byteio::{ByteIo, RawByteIo, Status, export_byteio, release_byteio, validate_range};

const FLAG_READ_ONLY: u32 = 1 << 0;
const FLAG_FAIL_READ: u32 = 1 << 1;
const FLAG_FAIL_WRITE: u32 = 1 << 2;
const FLAG_FAIL_FILL: u32 = 1 << 3;
const FLAG_FAIL_FLUSH: u32 = 1 << 4;
const FLAG_SHORT_READ: u32 = 1 << 5;
const FLAG_SHORT_WRITE: u32 = 1 << 6;

struct Memory {
    data: Mutex<Vec<u8>>,
    flags: u32,
}

impl Memory {
    fn size(&self) -> u64 {
        self.data.lock().unwrap().len() as u64
    }
}

impl ByteIo for Memory {
    fn size_bytes(&self) -> u64 {
        self.size()
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        let size = self.size();
        validate_range(size, offset, buffer.len() as u64)?;
        if buffer.is_empty() {
            return Ok(());
        }
        if self.flags & FLAG_FAIL_READ != 0 {
            return Err(Status::IoError);
        }
        if self.flags & FLAG_SHORT_READ != 0 && buffer.len() > 1 {
            let data = self.data.lock().unwrap();
            buffer[0] = data[offset as usize];
            return Err(Status::IoError);
        }
        let data = self.data.lock().unwrap();
        let start = offset as usize;
        buffer.copy_from_slice(&data[start..start + buffer.len()]);
        Ok(())
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        let size = self.size();
        validate_range(size, offset, data.len() as u64)?;
        if data.is_empty() {
            return Ok(());
        }
        if self.flags & FLAG_READ_ONLY != 0 {
            return Err(Status::ReadOnly);
        }
        if self.flags & FLAG_FAIL_WRITE != 0 {
            return Err(Status::IoError);
        }
        if self.flags & FLAG_SHORT_WRITE != 0 && data.len() > 1 {
            let mut bytes = self.data.lock().unwrap();
            bytes[offset as usize] = data[0];
            return Err(Status::IoError);
        }
        let mut bytes = self.data.lock().unwrap();
        let start = offset as usize;
        bytes[start..start + data.len()].copy_from_slice(data);
        Ok(())
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        let size = self.size();
        validate_range(size, offset, length)?;
        if length == 0 {
            return Ok(());
        }
        if self.flags & FLAG_READ_ONLY != 0 {
            return Err(Status::ReadOnly);
        }
        if self.flags & FLAG_FAIL_FILL != 0 {
            return Err(Status::IoError);
        }
        let mut bytes = self.data.lock().unwrap();
        bytes[offset as usize..(offset + length) as usize].fill(value);
        Ok(())
    }

    fn flush(&self) -> Result<(), Status> {
        if self.flags & FLAG_FAIL_FLUSH != 0 {
            Err(Status::IoError)
        } else {
            Ok(())
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn byteio_test_provider_create(size_bytes: u64, flags: u32) -> *mut RawByteIo {
    if size_bytes > 0x7fff_ffff {
        return std::ptr::null_mut();
    }
    let memory = Memory {
        data: Mutex::new(vec![0u8; size_bytes as usize]),
        flags,
    };
    export_byteio(Arc::new(memory))
}

#[unsafe(no_mangle)]
pub extern "C" fn byteio_test_provider_destroy(io: *mut RawByteIo) {
    unsafe { release_byteio(io) };
}
