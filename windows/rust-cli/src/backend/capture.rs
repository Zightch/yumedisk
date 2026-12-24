use std::fs::File;
use std::io::BufWriter;
use std::io::Write;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Instant;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use backend_rust::BackendError;
use backend_rust::Media;

use super::CliHost;
use super::types::AppResult;

const CAPTURE_MAGIC: &[u8; 8] = b"YDCAP1\0\0";
const CAPTURE_VERSION: u32 = 1;
const CAPTURE_HEADER_SIZE: u32 = 24;
const CAPTURE_RECORD_HEADER_SIZE: usize = 72;

const CAPTURE_OP_READ: u8 = 1;
const CAPTURE_OP_WRITE: u8 = 2;
const CAPTURE_PATH_DIRECT: u8 = 0;
const CAPTURE_PATH_CACHED: u8 = 1;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CaptureStatus {
    pub active: bool,
    pub path: Option<String>,
    pub records: u64,
    pub payload_bytes: u64,
    /* 采集写/收尾失败时的诊断；`Some` 表示 records/payload_bytes 不是完整落盘的结果。 */
    pub error: Option<String>,
}

struct CaptureState {
    writer: Box<dyn Write + Send>,
    path: PathBuf,
    records: u64,
    payload_bytes: u64,
    error: Option<String>,
}

impl std::fmt::Debug for CaptureState {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter
            .debug_struct("CaptureState")
            .field("path", &self.path)
            .field("records", &self.records)
            .field("payload_bytes", &self.payload_bytes)
            .field("error", &self.error)
            .finish_non_exhaustive()
    }
}

#[derive(Debug, Default)]
pub struct DiskCapture {
    active: AtomicBool,
    state: Mutex<Option<CaptureState>>,
}

impl DiskCapture {
    /* 活动判断、文件创建（会截断）、header 写入和状态安装都在同一把
    `state` 锁内完成。这样重复 start 在返回错误前不会碰任何文件；start
    是控制路径，锁内建文件可以接受。 */
    fn start(&self, path: PathBuf) -> Result<CaptureStatus, String> {
        let mut state = self.state.lock().expect("disk capture poisoned");
        if state.is_some() {
            return Err("capture-already-active".to_string());
        }
        let file =
            File::create(&path).map_err(|error| format!("capture-create-failed: {error}"))?;
        let writer: Box<dyn Write + Send> = Box::new(BufWriter::with_capacity(1024 * 1024, file));
        self.install(&mut state, path, writer)
    }

    #[cfg(test)]
    fn begin(&self, path: PathBuf, writer: Box<dyn Write + Send>) -> Result<CaptureStatus, String> {
        let mut state = self.state.lock().expect("disk capture poisoned");
        self.install(&mut state, path, writer)
    }

    /* 调用方必须持有 `state` 锁；检查和安装之间不会插入另一个 start。 */
    fn install(
        &self,
        state: &mut Option<CaptureState>,
        path: PathBuf,
        mut writer: Box<dyn Write + Send>,
    ) -> Result<CaptureStatus, String> {
        if state.is_some() {
            return Err("capture-already-active".to_string());
        }

        let mut header = Vec::with_capacity(CAPTURE_HEADER_SIZE as usize);
        header.extend_from_slice(CAPTURE_MAGIC);
        header.extend_from_slice(&CAPTURE_VERSION.to_le_bytes());
        header.extend_from_slice(&CAPTURE_HEADER_SIZE.to_le_bytes());
        header.extend_from_slice(&(CAPTURE_RECORD_HEADER_SIZE as u32).to_le_bytes());
        header.extend_from_slice(&0u32.to_le_bytes());
        writer
            .write_all(&header)
            .map_err(|error| format!("capture-write-failed: {error}"))?;

        let status = CaptureStatus {
            active: true,
            path: Some(path.to_string_lossy().into_owned()),
            records: 0,
            payload_bytes: 0,
            error: None,
        };
        *state = Some(CaptureState {
            writer,
            path,
            records: 0,
            payload_bytes: 0,
            error: None,
        });
        self.active.store(true, Ordering::Release);
        Ok(status)
    }

    #[cfg(test)]
    fn start_with_writer(
        &self,
        path: PathBuf,
        writer: Box<dyn Write + Send>,
    ) -> Result<CaptureStatus, String> {
        self.begin(path, writer)
    }

    fn stop(&self) -> CaptureStatus {
        self.active.store(false, Ordering::Release);
        let mut state = self.state.lock().expect("disk capture poisoned");
        let Some(mut capture) = state.take() else {
            return CaptureStatus {
                active: false,
                path: None,
                records: 0,
                payload_bytes: 0,
                error: None,
            };
        };
        let mut status = CaptureStatus {
            active: false,
            path: Some(capture.path.to_string_lossy().into_owned()),
            records: capture.records,
            payload_bytes: capture.payload_bytes,
            error: capture.error.take(),
        };
        if let Err(error) = capture.writer.flush() {
            let flush_error = format!("capture-flush-failed: {error}");
            status.error = Some(match status.error.take() {
                Some(previous) => format!("{previous}; {flush_error}"),
                None => flush_error,
            });
        }
        status
    }

    fn status(&self) -> CaptureStatus {
        let state = self.state.lock().expect("disk capture poisoned");
        match state.as_ref() {
            Some(capture) => CaptureStatus {
                active: self.active.load(Ordering::Acquire),
                path: Some(capture.path.to_string_lossy().into_owned()),
                records: capture.records,
                payload_bytes: capture.payload_bytes,
                error: capture.error.clone(),
            },
            None => CaptureStatus {
                active: false,
                path: None,
                records: 0,
                payload_bytes: 0,
                error: None,
            },
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn record(
        &self,
        device_id: u32,
        op: u8,
        path: u8,
        offset: u64,
        length: u64,
        status: i32,
        start_unix_ns: u64,
        end_unix_ns: u64,
        start_mono_ns: u64,
        duration_ns: u64,
        payload: &[u8],
    ) {
        if !self.active.load(Ordering::Acquire) {
            return;
        }

        let mut state = self.state.lock().expect("disk capture poisoned");
        let Some(capture) = state.as_mut() else {
            return;
        };
        let seq = capture.records;
        let mut record = Vec::with_capacity(CAPTURE_RECORD_HEADER_SIZE + payload.len());
        record.extend_from_slice(&seq.to_le_bytes());
        record.extend_from_slice(&start_unix_ns.to_le_bytes());
        record.extend_from_slice(&end_unix_ns.to_le_bytes());
        record.extend_from_slice(&start_mono_ns.to_le_bytes());
        record.extend_from_slice(&duration_ns.to_le_bytes());
        record.extend_from_slice(&offset.to_le_bytes());
        record.extend_from_slice(&device_id.to_le_bytes());
        record.push(op);
        record.push(path);
        record.extend_from_slice(&0u16.to_le_bytes());
        record.extend_from_slice(&status.to_le_bytes());
        record.extend_from_slice(&(length.min(u32::MAX as u64) as u32).to_le_bytes());
        record.extend_from_slice(&(payload.len().min(u32::MAX as usize) as u32).to_le_bytes());
        record.extend_from_slice(&0u32.to_le_bytes());
        record.extend_from_slice(payload);

        if let Err(error) = capture.writer.write_all(&record) {
            /* 失败记录不计数；错误保留到 stop/status，避免磁盘满时把残缺采集
            报告成正常完成。 */
            capture.error = Some(format!("capture-write-failed: {error}"));
            self.active.store(false, Ordering::Release);
            return;
        }
        capture.records += 1;
        capture.payload_bytes += payload.len() as u64;
    }
}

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

impl<M: Media> Media for TracingMedia<M> {
    fn size_bytes(&self) -> u64 {
        self.inner.size_bytes()
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        let started = Instant::now();
        let start_unix_ns = unix_ns(SystemTime::now());
        let start_mono_ns = mono_ns();
        let result = self.inner.read_locked(offset, buffer);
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

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        let started = Instant::now();
        let start_unix_ns = unix_ns(SystemTime::now());
        let start_mono_ns = mono_ns();
        let result = self.inner.write_locked(offset, data);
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

    fn media_section_handle(&self) -> Option<u64> {
        self.inner.media_section_handle()
    }
}

impl CliHost {
    pub fn start_disk_capture(&self, path: Option<&str>) -> AppResult<CaptureStatus> {
        let path = match path {
            Some(path) if !path.is_empty() => PathBuf::from(path),
            _ => {
                let stamp = SystemTime::now()
                    .duration_since(UNIX_EPOCH)
                    .map(|duration| duration.as_nanos())
                    .unwrap_or(0);
                std::env::temp_dir().join(format!("yumedisk-diskcap-{stamp}.ydcap"))
            }
        };
        self.disk_capture.start(path)
    }

    pub fn stop_disk_capture(&self) -> CaptureStatus {
        self.disk_capture.stop()
    }

    pub fn disk_capture_status(&self) -> CaptureStatus {
        self.disk_capture.status()
    }
}

fn unix_ns(time: SystemTime) -> u64 {
    time.duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_nanos().min(u64::MAX as u128) as u64)
        .unwrap_or(0)
}

/// 进程内单调时钟，用于和墙钟时间交叉校验，避免系统时间调整影响时序判断。
fn mono_ns() -> u64 {
    static START: OnceLock<Instant> = OnceLock::new();
    START
        .get_or_init(Instant::now)
        .elapsed()
        .as_nanos()
        .min(u64::MAX as u128) as u64
}

#[cfg(test)]
mod tests {
    use std::io;
    use std::io::Write;

    use super::*;
    use backend_rust::Media;

    struct DummyMedia {
        bytes: Vec<u8>,
    }

    /* 前 `fail_after` 次 write 成功，之后返回错误：header 占一次，record 是
    第二次，用来确定性地模拟磁盘满。 */
    struct FailingWriter {
        fail_after: usize,
        writes: usize,
    }

    impl Write for FailingWriter {
        fn write(&mut self, buffer: &[u8]) -> io::Result<usize> {
            if self.writes >= self.fail_after {
                return Err(io::Error::other("injected write failure"));
            }
            self.writes += 1;
            Ok(buffer.len())
        }

        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }

    struct FlushFailingWriter;

    impl Write for FlushFailingWriter {
        fn write(&mut self, buffer: &[u8]) -> io::Result<usize> {
            Ok(buffer.len())
        }

        fn flush(&mut self) -> io::Result<()> {
            Err(io::Error::other("injected flush failure"))
        }
    }

    impl Media for DummyMedia {
        fn size_bytes(&self) -> u64 {
            self.bytes.len() as u64
        }

        fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
            let begin = offset as usize;
            buffer.copy_from_slice(&self.bytes[begin..begin + buffer.len()]);
            Ok(())
        }

        fn write_locked(&self, _offset: u64, _data: &[u8]) -> Result<(), BackendError> {
            Ok(())
        }
    }

    fn read_u32(bytes: &[u8], at: usize) -> u32 {
        u32::from_le_bytes(bytes[at..at + 4].try_into().expect("u32 slice"))
    }

    fn read_u64(bytes: &[u8], at: usize) -> u64 {
        u64::from_le_bytes(bytes[at..at + 8].try_into().expect("u64 slice"))
    }

    fn unique_capture_path(tag: &str) -> PathBuf {
        use std::sync::atomic::AtomicU64;
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let serial = NEXT.fetch_add(1, Ordering::Relaxed);
        std::env::temp_dir().join(format!(
            "ydcap-test-{tag}-{}-{serial}.ydcap",
            SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .map(|duration| duration.as_nanos())
                .unwrap_or(0)
        ))
    }

    #[test]
    fn capture_writes_header_and_read_write_records() {
        let path = std::env::temp_dir().join(format!(
            "ydcap-test-{}.ydcap",
            std::time::SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .expect("clock after epoch")
                .as_nanos()
        ));
        let capture = Arc::new(DiskCapture::default());
        let status = capture.start(path.clone()).expect("capture start");
        assert!(status.active);
        assert_eq!(
            status.path.as_deref(),
            Some(path.to_str().expect("utf8 path"))
        );

        let media = TracingMedia::new(
            DummyMedia {
                bytes: vec![0xA5; 64],
            },
            Arc::clone(&capture),
            7,
            true,
        );
        let mut buffer = [0u8; 16];
        media
            .read_locked(16, &mut buffer)
            .expect("captured read should succeed");
        media
            .write_locked(32, &[1, 2, 3, 4, 5, 6, 7, 8])
            .expect("captured write should succeed");
        let status = capture.stop();
        assert!(!status.active);
        assert_eq!(status.records, 2);
        assert_eq!(status.payload_bytes, 24);
        assert_eq!(status.error, None, "successful capture has no error");
        drop(media);

        let bytes = std::fs::read(&path).expect("read capture file");
        assert_eq!(&bytes[0..8], CAPTURE_MAGIC);
        assert_eq!(read_u32(&bytes, 8), CAPTURE_VERSION);
        assert_eq!(read_u32(&bytes, 12), CAPTURE_HEADER_SIZE);
        assert_eq!(read_u32(&bytes, 16), CAPTURE_RECORD_HEADER_SIZE as u32);

        let first = CAPTURE_HEADER_SIZE as usize;
        assert_eq!(read_u64(&bytes, first), 0, "first record seq");
        assert_eq!(bytes[first + 52], CAPTURE_OP_READ);
        assert_eq!(bytes[first + 53], CAPTURE_PATH_CACHED);
        assert_eq!(read_u32(&bytes, first + 48), 7, "device id");
        assert_eq!(read_u32(&bytes, first + 60), 16, "read length");
        assert_eq!(read_u32(&bytes, first + 64), 16, "read payload length");
        assert!(
            read_u64(&bytes, first + 16) >= read_u64(&bytes, first + 8),
            "end time must not precede start time"
        );
        assert_eq!(
            &bytes[first + CAPTURE_RECORD_HEADER_SIZE..first + CAPTURE_RECORD_HEADER_SIZE + 16],
            &[0xA5; 16]
        );

        let second = first + CAPTURE_RECORD_HEADER_SIZE + 16;
        assert_eq!(read_u64(&bytes, second), 1, "second record seq");
        assert_eq!(bytes[second + 52], CAPTURE_OP_WRITE);
        assert_eq!(read_u64(&bytes, second + 40), 32, "write offset");
        assert_eq!(read_u32(&bytes, second + 60), 8, "write length");
        assert_eq!(
            &bytes[second + CAPTURE_RECORD_HEADER_SIZE..second + CAPTURE_RECORD_HEADER_SIZE + 8],
            &[1, 2, 3, 4, 5, 6, 7, 8]
        );

        std::fs::remove_file(&path).expect("remove capture file");
    }

    #[test]
    fn capture_rejects_a_second_start_until_stopped() {
        let path = unique_capture_path("double");
        let capture = DiskCapture::default();
        capture.start(path.clone()).expect("first start");
        assert_eq!(
            capture.start(path.clone()).expect_err("second start"),
            "capture-already-active"
        );
        capture.stop();
        std::fs::remove_file(&path).expect("remove capture file");
    }

    #[test]
    fn rejected_start_does_not_truncate_the_active_capture_file() {
        let path = unique_capture_path("active");
        std::fs::write(&path, b"existing capture bytes that must survive")
            .expect("seed capture file");
        let capture = DiskCapture::default();
        /* 以不截断的方式打开，start_with_writer 只负责安装状态和写 header。 */
        let file = std::fs::OpenOptions::new()
            .write(true)
            .open(&path)
            .expect("reopen capture file");
        capture
            .start_with_writer(path.clone(), Box::new(file))
            .expect("first start should install the capture");
        let before = std::fs::read(&path).expect("snapshot capture file");
        assert!(
            !before.is_empty(),
            "active capture file should already contain bytes"
        );

        assert_eq!(
            capture.start(path.clone()).expect_err("second start"),
            "capture-already-active"
        );
        assert_eq!(
            std::fs::read(&path).expect("read after rejected start"),
            before,
            "a rejected start must not truncate the active capture file"
        );

        capture.stop();
        std::fs::remove_file(&path).expect("remove capture file");
    }

    #[test]
    fn rejected_start_does_not_truncate_an_existing_file_on_another_path() {
        let active_path = unique_capture_path("active-other");
        let existing_path = unique_capture_path("existing");
        let existing_bytes = b"do not truncate this unrelated file".to_vec();
        std::fs::write(&existing_path, &existing_bytes).expect("seed existing file");

        let capture = DiskCapture::default();
        capture.start(active_path.clone()).expect("first start");
        assert_eq!(
            capture
                .start(existing_path.clone())
                .expect_err("second start"),
            "capture-already-active"
        );
        assert_eq!(
            std::fs::read(&existing_path).expect("read existing file"),
            existing_bytes,
            "a rejected start must not truncate any other file"
        );

        capture.stop();
        std::fs::remove_file(&active_path).expect("remove active capture file");
        std::fs::remove_file(&existing_path).expect("remove existing file");
    }

    #[test]
    fn record_write_failure_is_reported_and_keeps_record_uncounted() {
        let capture = DiskCapture::default();
        capture
            .start_with_writer(
                PathBuf::from("injected-record.ydcap"),
                Box::new(FailingWriter {
                    fail_after: 1,
                    writes: 0,
                }),
            )
            .expect("capture should start with an injected writer");

        capture.record(
            7,
            CAPTURE_OP_READ,
            CAPTURE_PATH_DIRECT,
            0,
            4,
            0,
            1,
            2,
            3,
            4,
            &[1, 2, 3, 4],
        );

        let status = capture.status();
        assert!(!status.active, "write failure disables capture");
        assert_eq!(status.records, 0, "failed record must not be counted");
        assert_eq!(status.payload_bytes, 0);
        let error = status.error.as_deref().expect("write error should be kept");
        assert!(
            error.contains("capture-write-failed"),
            "unexpected error text: {error}"
        );

        let stopped = capture.stop();
        assert!(!stopped.active);
        assert_eq!(stopped.records, 0);
        assert!(
            stopped
                .error
                .as_deref()
                .is_some_and(|error| error.contains("capture-write-failed")),
            "stop must preserve the write error"
        );
    }

    #[test]
    fn stop_flush_failure_is_reported_as_incomplete_capture() {
        let capture = DiskCapture::default();
        capture
            .start_with_writer(
                PathBuf::from("injected-flush.ydcap"),
                Box::new(FlushFailingWriter),
            )
            .expect("capture should start with an injected writer");

        capture.record(
            7,
            CAPTURE_OP_WRITE,
            CAPTURE_PATH_CACHED,
            0,
            4,
            0,
            1,
            2,
            3,
            4,
            &[5, 6, 7, 8],
        );
        assert_eq!(capture.status().records, 1);

        let stopped = capture.stop();
        assert!(!stopped.active);
        assert_eq!(stopped.records, 1);
        let error = stopped
            .error
            .as_deref()
            .expect("flush error should be kept");
        assert!(
            error.contains("capture-flush-failed"),
            "unexpected error text: {error}"
        );
    }
}
