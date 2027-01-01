use byteio::{
    ByteIo, ImportedByteIo, RawByteIo, Status, export_byteio, release_byteio, validate_range,
};
use std::sync::{Arc, Mutex};

fn exercise(io: &dyn ByteIo) -> Result<(), Status> {
    if io.size_bytes() != 64 {
        return Err(Status::InvalidArgument);
    }
    io.write_at(1, b"ABC")?;
    io.fill_range(2, 1, b'!')?;
    io.flush()?;
    let mut data = [0; 5];
    io.read_at(0, &mut data)?;
    io.write_at(64, &[])?;
    if &data != b"\0A!C\0" || io.fill_range(64, 1, 0) != Err(Status::OutOfRange) {
        return Err(Status::IoError);
    }
    Ok(())
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn demo_use(raw: *mut RawByteIo) -> i32 {
    // The host keeps the provider alive for this entire synchronous call.
    let result = unsafe { ImportedByteIo::from_raw(raw) }.and_then(|io| exercise(&io));
    i32::from(result.is_err())
}

struct Memory(Mutex<[u8; 64]>);

impl Memory {
    fn access(&self, offset: u64, len: u64, op: impl FnOnce(&mut [u8])) -> Result<(), Status> {
        validate_range(self.size_bytes(), offset, len)?;
        if len != 0 {
            let mut bytes = self.0.lock().map_err(|_| Status::IoError)?;
            op(&mut bytes[offset as usize..(offset + len) as usize]);
        }
        Ok(())
    }
}

impl ByteIo for Memory {
    fn size_bytes(&self) -> u64 {
        64
    }
    fn read_at(&self, offset: u64, dst: &mut [u8]) -> Result<(), Status> {
        self.access(offset, dst.len() as u64, |s| dst.copy_from_slice(s))
    }
    fn write_at(&self, offset: u64, src: &[u8]) -> Result<(), Status> {
        self.access(offset, src.len() as u64, |s| s.copy_from_slice(src))
    }
    fn fill_range(&self, offset: u64, len: u64, value: u8) -> Result<(), Status> {
        self.access(offset, len, |s| s.fill(value))
    }
    fn flush(&self) -> Result<(), Status> {
        Ok(())
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn demo_create() -> *mut RawByteIo {
    export_byteio(Arc::new(Memory(Mutex::new([0; 64]))))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn demo_destroy(raw: *mut RawByteIo) {
    unsafe { release_byteio(raw) };
}
