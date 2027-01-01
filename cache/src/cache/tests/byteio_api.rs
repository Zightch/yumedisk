use super::*;
use std::sync::Mutex;
use std::sync::atomic::AtomicUsize;

struct ProbeInner {
    data: Mutex<Vec<u8>>,
    flush_result: Mutex<Status>,
    flush_calls: AtomicUsize,
}

#[derive(Clone)]
struct FlushProbe {
    inner: Arc<ProbeInner>,
}

impl FlushProbe {
    fn new(size: usize) -> Self {
        Self {
            inner: Arc::new(ProbeInner {
                data: Mutex::new(vec![0u8; size]),
                flush_result: Mutex::new(Status::Ok),
                flush_calls: AtomicUsize::new(0),
            }),
        }
    }

    fn data(&self) -> Vec<u8> {
        self.inner.data.lock().unwrap().clone()
    }

    fn set_flush(&self, status: Status) {
        *self.inner.flush_result.lock().unwrap() = status;
    }

    fn flush_calls(&self) -> usize {
        self.inner.flush_calls.load(Ordering::SeqCst)
    }
}

impl ::byteio::ByteIo for FlushProbe {
    fn size_bytes(&self) -> u64 {
        self.inner.data.lock().unwrap().len() as u64
    }
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        ::byteio::validate_range(self.size_bytes(), offset, buffer.len() as u64)?;
        if buffer.is_empty() {
            return Ok(());
        }
        let data = self.inner.data.lock().unwrap();
        buffer.copy_from_slice(&data[offset as usize..offset as usize + buffer.len()]);
        Ok(())
    }
    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        ::byteio::validate_range(self.size_bytes(), offset, data.len() as u64)?;
        if data.is_empty() {
            return Ok(());
        }
        let mut bytes = self.inner.data.lock().unwrap();
        bytes[offset as usize..offset as usize + data.len()].copy_from_slice(data);
        Ok(())
    }
    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        ::byteio::validate_range(self.size_bytes(), offset, length)?;
        self.inner.data.lock().unwrap()[offset as usize..(offset + length) as usize].fill(value);
        Ok(())
    }
    fn flush(&self) -> Result<(), Status> {
        self.inner.flush_calls.fetch_add(1, Ordering::SeqCst);
        let result = *self.inner.flush_result.lock().unwrap();
        if result == Status::Ok {
            Ok(())
        } else {
            Err(result)
        }
    }
}

#[test]
fn cache_byteio_flush_drains_then_propagates_lower_flush_result() {
    let lower = FlushProbe::new(64 * 1024);
    let cache = Arc::new(Cache::new(test_config(8), lower.clone()).unwrap());
    let io = cache.byteio();
    io.write_at(3, &[0xAA; 12]).unwrap();
    assert!(cache.has_dirty_data());
    let mut got = [0u8; 12];
    io.read_at(3, &mut got).unwrap();
    assert_eq!(got, [0xAA; 12]);
    assert_eq!(&lower.data()[3..15], &[0u8; 12]);
    io.flush().unwrap();
    assert_eq!(lower.flush_calls(), 1);
    assert_eq!(&lower.data()[3..15], &[0xAA; 12]);

    lower.set_flush(Status::Unsupported);
    io.write_at(20, &[0xBB; 4]).unwrap();
    assert_eq!(io.flush(), Err(Status::Unsupported));
    assert_eq!(&lower.data()[20..24], &[0xBB; 4]);

    lower.set_flush(Status::IoError);
    io.fill_range(30, 5, 0xCC).unwrap();
    assert_eq!(io.flush(), Err(Status::IoError));
    assert_eq!(&lower.data()[30..35], &[0xCC; 5]);

    assert_eq!(
        io.read_at(64 * 1024, &mut [0u8; 1]),
        Err(Status::OutOfRange)
    );
    assert_eq!(io.write_at(64 * 1024, &[]), Ok(()));
    assert_eq!(io.read_at(64 * 1024 + 1, &mut []), Err(Status::OutOfRange));
    assert_eq!(io.fill_range(64 * 1024, 0, 1), Ok(()));

    cache.stop();
    assert_eq!(io.read_at(0, &mut [0u8; 1]), Err(Status::InvalidState));
    assert_eq!(io.write_at(0, &[1]), Err(Status::InvalidState));
    assert_eq!(io.flush(), Err(Status::InvalidState));
}
