use super::{
    CAPTURE_OP_READ, CAPTURE_OP_WRITE, CAPTURE_PATH_CACHED, CAPTURE_PATH_DIRECT, DiskCapture,
    mono_ns, unix_ns,
};
use backend_rust::{BackendError, DiskCallbacks};
use byteio::{ByteIo, Status};
use host_media::Media;
use std::sync::Arc;
use std::time::{Instant, SystemTime};

pub struct TracingMedia<M: Media> {
    inner: M,
    capture: Arc<DiskCapture>,
    device_id: u32,
    cached: bool,
}

impl<M: Media> TracingMedia<M> {
    pub fn new(inner: M, capture: Arc<DiskCapture>, device_id: u32, cached: bool) -> Self {
        Self {
            inner,
            capture,
            device_id,
            cached,
        }
    }
}

impl<M: Media> ByteIo for TracingMedia<M> {
    fn size_bytes(&self) -> u64 {
        ByteIo::size_bytes(&self.inner)
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        let started = Instant::now();
        let start_unix_ns = unix_ns(SystemTime::now());
        let start_mono_ns = mono_ns();
        let result = self.inner.read_at(offset, buffer);
        let end_unix_ns = unix_ns(SystemTime::now());
        self.capture.record(
            self.device_id,
            CAPTURE_OP_READ,
            if self.cached {
                CAPTURE_PATH_CACHED
            } else {
                CAPTURE_PATH_DIRECT
            },
            offset,
            buffer.len() as u64,
            if result.is_ok() { 0 } else { 1 },
            start_unix_ns,
            end_unix_ns,
            start_mono_ns,
            started.elapsed().as_nanos() as u64,
            if result.is_ok() { buffer } else { &[] },
        );
        result
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        let started = Instant::now();
        let start_unix_ns = unix_ns(SystemTime::now());
        let start_mono_ns = mono_ns();
        let result = self.inner.write_at(offset, data);
        let end_unix_ns = unix_ns(SystemTime::now());
        self.capture.record(
            self.device_id,
            CAPTURE_OP_WRITE,
            if self.cached {
                CAPTURE_PATH_CACHED
            } else {
                CAPTURE_PATH_DIRECT
            },
            offset,
            data.len() as u64,
            if result.is_ok() { 0 } else { 1 },
            start_unix_ns,
            end_unix_ns,
            start_mono_ns,
            started.elapsed().as_nanos() as u64,
            data,
        );
        result
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        self.inner.fill_range(offset, length, value)
    }

    fn flush(&self) -> Result<(), Status> {
        self.inner.flush()
    }
}

impl<M: Media> DiskCallbacks for TracingMedia<M> {
    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        self.inner.source_ptr(offset, length)
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        self.inner.target_ptr(offset, length)
    }

    fn cache_busy(&self) -> bool {
        self.inner.cache_busy()
    }

    fn discard_pending(&self) {
        self.inner.discard_pending();
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        self.inner.adopt_pending(writes)
    }

    fn adopted_count(&self) -> usize {
        self.inner.adopted_count()
    }

    fn flush_page(&self) -> Result<(), BackendError> {
        self.inner.flush_page()
    }
}

impl<M: Media> Media for TracingMedia<M> {
    fn section_handle(&self) -> Option<u64> {
        self.inner.section_handle()
    }
}
