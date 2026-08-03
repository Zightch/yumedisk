use std::collections::VecDeque;
use std::fs::{self, File, OpenOptions};
use std::io::{BufWriter, Write};
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const CONTROL_RING_CAPACITY: usize = 512;
const DATA_RING_CAPACITY: usize = 2048;
const TRACE_ENV: &str = "YUMEDISK_NETWORK_TRACE_DIR";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TraceIoOperation {
    ReadAt,
    WriteAt,
}

impl TraceIoOperation {
    pub(crate) fn opcode(self) -> u8 {
        match self {
            Self::ReadAt => 0x10,
            Self::WriteAt => 0x11,
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub(crate) enum TraceEventKind {
    ScsiRequest,
    ScsiResponse,
    DataQueue,
    DataResponse,
    ControlQueue,
    ControlResponse,
    FrameReceived,
    FrameSendBegin,
    FrameSendEnd,
    DropMarker,
}

impl TraceEventKind {
    fn name(self) -> &'static str {
        match self {
            Self::ScsiRequest => "scsi_request",
            Self::ScsiResponse => "scsi_response",
            Self::DataQueue => "data_queue",
            Self::DataResponse => "data_response",
            Self::ControlQueue => "control_queue",
            Self::ControlResponse => "control_response",
            Self::FrameReceived => "frame_received",
            Self::FrameSendBegin => "frame_send_begin",
            Self::FrameSendEnd => "frame_send_end",
            Self::DropMarker => "drop_marker",
        }
    }

    fn is_control(self) -> bool {
        matches!(
            self,
            Self::ControlQueue | Self::ControlResponse | Self::DropMarker
        )
    }
}

#[derive(Debug, Clone, Copy)]
struct TraceEvent {
    kind: TraceEventKind,
    mono_ns: u64,
    frame_id: u64,
    operation_id: u64,
    request_id: u64,
    session_id: u64,
    opcode: u8,
    priority: u8,
    bytes: u32,
    offset: u64,
    length: u32,
    duration_ns: u64,
    result: u8,
}

#[derive(Debug)]
struct TraceRing {
    events: VecDeque<TraceEvent>,
    capacity: usize,
    dropped: u64,
}

impl TraceRing {
    fn new(capacity: usize) -> Self {
        Self {
            events: VecDeque::with_capacity(capacity),
            capacity,
            dropped: 0,
        }
    }

    fn push(&mut self, event: TraceEvent) -> bool {
        if self.events.len() >= self.capacity {
            self.dropped = self.dropped.saturating_add(1);
            return false;
        }
        let was_empty = self.events.is_empty();
        self.events.push_back(event);
        was_empty
    }

    fn pop(&mut self) -> Option<TraceEvent> {
        self.events.pop_front()
    }

    fn len(&self) -> usize {
        self.events.len()
    }
}

#[derive(Debug)]
struct TraceState {
    control: TraceRing,
    data: TraceRing,
    closed: bool,
    flush_requested: u64,
    flushed: u64,
    written: u64,
}

#[derive(Debug)]
struct TraceInner {
    state: Mutex<TraceState>,
    ready: Condvar,
    origin: Instant,
    origin_wall_ns: i128,
    next_id: AtomicU64,
    enabled: bool,
}

#[derive(Debug)]
pub(crate) struct TraceController {
    inner: Arc<TraceInner>,
    worker: Mutex<Option<thread::JoinHandle<()>>>,
    drop_debug_path: Option<PathBuf>,
}

#[derive(Debug, Clone)]
pub(crate) struct TraceRecorder {
    inner: Arc<TraceInner>,
}

#[derive(Debug, Clone, Copy, Default)]
pub struct TraceSnapshot {
    pub enabled: bool,
    pub control_queued: usize,
    pub data_queued: usize,
    pub control_dropped: u64,
    pub data_dropped: u64,
    pub written: u64,
}

#[derive(Debug)]
pub struct TraceSpan {
    pub(crate) recorder: Option<TraceRecorder>,
    pub(crate) operation_id: u64,
    pub(crate) opcode: u8,
    pub(crate) session_id: u64,
    pub(crate) offset: u64,
    pub(crate) length: u32,
    pub(crate) started_at: Instant,
}

impl TraceController {
    pub(crate) fn from_env(component: &str) -> Self {
        let directory = std::env::var_os(TRACE_ENV).map(std::path::PathBuf::from);
        Self::new(directory.as_deref(), component)
    }

    pub(crate) fn new(directory: Option<&Path>, component: &str) -> Self {
        let origin = Instant::now();
        let origin_wall_ns = unix_now_ns();
        let Some(directory) = directory else {
            return Self::disabled(origin, origin_wall_ns);
        };

        let file = match open_trace_file(directory, component, origin_wall_ns) {
            Ok(file) => file,
            Err(error) => {
                eprintln!("network-trace disabled: {}", error);
                return Self::disabled(origin, origin_wall_ns);
            }
        };
        let inner = Arc::new(TraceInner {
            state: Mutex::new(TraceState {
                control: TraceRing::new(CONTROL_RING_CAPACITY),
                data: TraceRing::new(DATA_RING_CAPACITY),
                closed: false,
                flush_requested: 0,
                flushed: 0,
                written: 0,
            }),
            ready: Condvar::new(),
            origin,
            origin_wall_ns,
            next_id: AtomicU64::new(1),
            enabled: true,
        });
        let worker_inner = Arc::clone(&inner);
        let worker = thread::Builder::new()
            .name(format!("yumedisk-trace-{}", component))
            .spawn(move || run_trace_worker(worker_inner, file))
            .expect("network trace worker should start");
        Self {
            inner,
            worker: Mutex::new(Some(worker)),
            drop_debug_path: Some(drop_debug_file_path(directory, component, origin_wall_ns)),
        }
    }

    fn disabled(origin: Instant, origin_wall_ns: i128) -> Self {
        Self {
            inner: Arc::new(TraceInner {
                state: Mutex::new(TraceState {
                    control: TraceRing::new(0),
                    data: TraceRing::new(0),
                    closed: true,
                    flush_requested: 0,
                    flushed: 0,
                    written: 0,
                }),
                ready: Condvar::new(),
                origin,
                origin_wall_ns,
                next_id: AtomicU64::new(1),
                enabled: false,
            }),
            worker: Mutex::new(None),
            drop_debug_path: None,
        }
    }

    pub(crate) fn recorder(&self) -> TraceRecorder {
        TraceRecorder {
            inner: Arc::clone(&self.inner),
        }
    }

    pub(crate) fn shutdown(&self) {
        if !self.inner.enabled {
            return;
        }
        {
            let mut state = self.inner.state.lock().expect("trace state poisoned");
            state.closed = true;
            self.inner.ready.notify_all();
        }
        if let Some(worker) = self.worker.lock().expect("trace worker poisoned").take() {
            let _ = worker.join();
        }
    }

    pub(crate) fn write_drop_debug(&self, report: &str) {
        let Some(path) = &self.drop_debug_path else {
            return;
        };
        let Ok(mut file) = OpenOptions::new().create(true).append(true).open(path) else {
            return;
        };
        let _ = writeln!(
            file,
            "# yumedisk-network-drop-debug version=1 wall_unix_ns={}",
            unix_now_ns()
        );
        let _ = writeln!(file, "{}", report);
        let _ = file.flush();
    }
}

impl Drop for TraceController {
    fn drop(&mut self) {
        self.shutdown();
    }
}

impl TraceRecorder {
    pub(crate) fn is_enabled(&self) -> bool {
        self.inner.enabled
    }

    pub(crate) fn next_id(&self) -> u64 {
        if !self.is_enabled() {
            return 0;
        }
        let id = self.inner.next_id.fetch_add(1, Ordering::Relaxed);
        if id == 0 {
            self.inner.next_id.fetch_add(1, Ordering::Relaxed)
        } else {
            id
        }
    }

    pub(crate) fn record_frame(
        &self,
        kind: TraceEventKind,
        frame_id: u64,
        request_id: u64,
        session_id: u64,
        opcode: u8,
        priority: u8,
        bytes: usize,
        duration: Duration,
        result: bool,
    ) {
        let event = TraceEvent {
            kind,
            mono_ns: self.elapsed_ns(),
            frame_id,
            operation_id: 0,
            request_id,
            session_id,
            opcode,
            priority,
            bytes: bytes.min(u32::MAX as usize) as u32,
            offset: 0,
            length: 0,
            duration_ns: duration.as_nanos().min(u64::MAX as u128) as u64,
            result: result as u8,
        };
        let control = priority != 1 || (opcode != 0x10 && opcode != 0x11);
        self.record_on_lane(event, control);
    }

    pub(crate) fn record_io(
        &self,
        kind: TraceEventKind,
        operation_id: u64,
        request_id: u64,
        session_id: u64,
        opcode: u8,
        offset: u64,
        length: u32,
        duration: Duration,
        result: bool,
    ) {
        self.record(TraceEvent {
            kind,
            mono_ns: self.elapsed_ns(),
            frame_id: 0,
            operation_id,
            request_id,
            session_id,
            opcode,
            priority: 0,
            bytes: length,
            offset,
            length,
            duration_ns: duration.as_nanos().min(u64::MAX as u128) as u64,
            result: result as u8,
        });
    }

    pub(crate) fn record_drop_marker(&self) {
        self.record(TraceEvent {
            kind: TraceEventKind::DropMarker,
            mono_ns: self.elapsed_ns(),
            frame_id: 0,
            operation_id: 0,
            request_id: 0,
            session_id: 0,
            opcode: 0,
            priority: 0,
            bytes: 0,
            offset: 0,
            length: 0,
            duration_ns: 0,
            result: 0,
        });
    }

    pub(crate) fn snapshot(&self) -> TraceSnapshot {
        let state = self.inner.state.lock().expect("trace state poisoned");
        TraceSnapshot {
            enabled: self.inner.enabled,
            control_queued: state.control.len(),
            data_queued: state.data.len(),
            control_dropped: state.control.dropped,
            data_dropped: state.data.dropped,
            written: state.written,
        }
    }

    pub(crate) fn flush_for_drop(&self, timeout: Duration) {
        if !self.is_enabled() {
            return;
        }
        let deadline = Instant::now() + timeout;
        let mut state = self.inner.state.lock().expect("trace state poisoned");
        state.flush_requested = state.flush_requested.wrapping_add(1);
        let generation = state.flush_requested;
        self.inner.ready.notify_one();
        while state.flushed < generation && !state.closed {
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                break;
            }
            let (next, wait) = self
                .inner
                .ready
                .wait_timeout(state, remaining)
                .expect("trace state poisoned");
            state = next;
            if wait.timed_out() {
                break;
            }
        }
    }

    fn elapsed_ns(&self) -> u64 {
        self.inner.origin.elapsed().as_nanos().min(u64::MAX as u128) as u64
    }

    fn record(&self, event: TraceEvent) {
        if !self.is_enabled() {
            return;
        }
        self.record_on_lane(event, event.kind.is_control());
    }

    fn record_on_lane(&self, event: TraceEvent, control: bool) {
        let mut state = self.inner.state.lock().expect("trace state poisoned");
        if state.closed {
            return;
        }
        let wake = if control {
            state.control.push(event)
        } else {
            state.data.push(event)
        };
        if wake {
            self.inner.ready.notify_one();
        }
    }
}

impl TraceSpan {
    pub fn finish(mut self, result: bool) {
        let Some(recorder) = self.recorder.take() else {
            return;
        };
        recorder.record_io(
            TraceEventKind::ScsiResponse,
            self.operation_id,
            0,
            self.session_id,
            self.opcode,
            self.offset,
            self.length,
            self.started_at.elapsed(),
            result,
        );
    }
}

impl Drop for TraceSpan {
    fn drop(&mut self) {
        let Some(recorder) = self.recorder.take() else {
            return;
        };
        recorder.record_io(
            TraceEventKind::ScsiResponse,
            self.operation_id,
            0,
            self.session_id,
            self.opcode,
            self.offset,
            self.length,
            self.started_at.elapsed(),
            false,
        );
    }
}

fn run_trace_worker(inner: Arc<TraceInner>, file: File) {
    let mut writer = BufWriter::new(file);
    let _ = writeln!(
        writer,
        "# yumedisk-network-trace version=1 origin_wall_unix_ns={} columns=mono_ns wall_unix_ns event frame_id operation_id request_id session_id opcode priority bytes offset length duration_ns result",
        inner.origin_wall_ns
    );
    let _ = writer.flush();

    loop {
        let mut events = Vec::with_capacity(256);
        let mut should_exit = false;
        let mut state = inner.state.lock().expect("trace state poisoned");
        while state.control.len() == 0
            && state.data.len() == 0
            && !state.closed
            && state.flushed >= state.flush_requested
        {
            state = inner.ready.wait(state).expect("trace state poisoned");
        }
        while let Some(event) = state.control.pop() {
            events.push(event);
            if events.len() >= 256 {
                break;
            }
        }
        while events.len() < 256 {
            let Some(event) = state.data.pop() else {
                break;
            };
            events.push(event);
        }
        if state.closed && state.control.len() == 0 && state.data.len() == 0 {
            should_exit = true;
        }
        drop(state);

        for event in &events {
            let wall_ns = inner
                .origin_wall_ns
                .saturating_add(i128::from(event.mono_ns));
            let _ = writeln!(
                writer,
                "{} {} {} {} {} {} {} {} {} {} {} {} {} {}",
                event.mono_ns,
                wall_ns,
                event.kind.name(),
                event.frame_id,
                event.operation_id,
                event.request_id,
                event.session_id,
                event.opcode,
                event.priority,
                event.bytes,
                event.offset,
                event.length,
                event.duration_ns,
                event.result
            );
        }
        if !events.is_empty() {
            let _ = writer.flush();
        }

        let mut state = inner.state.lock().expect("trace state poisoned");
        state.written = state.written.saturating_add(events.len() as u64);
        if state.control.len() == 0
            && state.data.len() == 0
            && state.flushed < state.flush_requested
        {
            state.flushed = state.flush_requested;
            inner.ready.notify_all();
        }
        drop(state);
        if should_exit {
            return;
        }
    }
}

fn open_trace_file(
    directory: &Path,
    component: &str,
    origin_wall_ns: i128,
) -> std::io::Result<File> {
    fs::create_dir_all(directory)?;
    let component = component
        .chars()
        .map(|ch| {
            if ch.is_ascii_alphanumeric() || ch == '-' || ch == '_' {
                ch
            } else {
                '_'
            }
        })
        .collect::<String>();
    let path = directory.join(format!(
        "network-trace-{}-{}-{}.log",
        component,
        std::process::id(),
        origin_wall_ns
    ));
    OpenOptions::new().create(true).append(true).open(path)
}

fn drop_debug_file_path(directory: &Path, component: &str, origin_wall_ns: i128) -> PathBuf {
    let component = component
        .chars()
        .map(|ch| {
            if ch.is_ascii_alphanumeric() || ch == '-' || ch == '_' {
                ch
            } else {
                '_'
            }
        })
        .collect::<String>();
    directory.join(format!(
        "network-drop-debug-{}-{}-{}.log",
        component,
        std::process::id(),
        origin_wall_ns
    ))
}

fn unix_now_ns() -> i128 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos() as i128
}

#[cfg(test)]
mod tests {
    use super::{TraceController, TraceEventKind, TraceRing};
    use std::time::Duration;

    #[test]
    fn disabled_trace_is_non_blocking_and_does_not_panic() {
        let trace = TraceController::new(None, "test");
        let recorder = trace.recorder();
        for _ in 0..10_000 {
            recorder.record_frame(
                TraceEventKind::DataQueue,
                0,
                1,
                2,
                3,
                0,
                4096,
                Duration::ZERO,
                true,
            );
        }
        assert!(!recorder.snapshot().enabled);
    }

    #[test]
    fn control_ring_is_not_evicted_by_data_ring_pressure() {
        let mut data = TraceRing::new(1);
        let mut control = TraceRing::new(1);
        let data_event = super::TraceEvent {
            kind: TraceEventKind::DataQueue,
            mono_ns: 0,
            frame_id: 0,
            operation_id: 0,
            request_id: 1,
            session_id: 1,
            opcode: 0x10,
            priority: 1,
            bytes: 1,
            offset: 0,
            length: 1,
            duration_ns: 0,
            result: 1,
        };
        assert!(data.push(data_event));
        assert!(!data.push(data_event));
        assert_eq!(data.dropped, 1);

        let control_event = super::TraceEvent {
            kind: TraceEventKind::ControlQueue,
            ..data_event
        };
        assert!(control.push(control_event));
        assert_eq!(control.dropped, 0);
        assert!(control.pop().is_some());
    }
}
