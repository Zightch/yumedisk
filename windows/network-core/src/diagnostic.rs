use std::collections::VecDeque;
use std::fs::{self, File, OpenOptions};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const DIAGNOSTIC_RING_CAPACITY: usize = 4096;

#[derive(Debug)]
struct DiagnosticEvent {
    line: String,
}

#[derive(Debug)]
struct DiagnosticState {
    events: VecDeque<DiagnosticEvent>,
    closed: bool,
    flush_requested: u64,
    flushed: u64,
}

#[derive(Debug)]
struct DiagnosticInner {
    state: Mutex<DiagnosticState>,
    ready: Condvar,
    origin: Instant,
    origin_wall_ns: i128,
    next_incident_id: AtomicU64,
    enabled: bool,
}

#[derive(Debug)]
pub(crate) struct DiagnosticController {
    inner: Arc<DiagnosticInner>,
    worker: Mutex<Option<thread::JoinHandle<()>>>,
}

#[derive(Debug, Clone)]
pub(crate) struct DiagnosticRecorder {
    inner: Arc<DiagnosticInner>,
}

impl DiagnosticController {
    pub(crate) fn from_env(component: &str) -> Self {
        let directory = std::env::var_os("YUMEDISK_NETWORK_TRACE_DIR").map(PathBuf::from);
        Self::new(directory.as_deref(), component)
    }

    pub(crate) fn new(directory: Option<&Path>, component: &str) -> Self {
        let origin = Instant::now();
        let origin_wall_ns = unix_now_ns();
        let Some(directory) = directory else {
            return Self::disabled(origin, origin_wall_ns);
        };

        let path = diagnostic_file_path(directory, component, origin_wall_ns);
        let file = match open_diagnostic_file(&path) {
            Ok(file) => file,
            Err(error) => {
                eprintln!("network-diagnostic disabled: {}", error);
                return Self::disabled(origin, origin_wall_ns);
            }
        };
        let inner = Arc::new(DiagnosticInner {
            state: Mutex::new(DiagnosticState {
                events: VecDeque::with_capacity(DIAGNOSTIC_RING_CAPACITY),
                closed: false,
                flush_requested: 0,
                flushed: 0,
            }),
            ready: Condvar::new(),
            origin,
            origin_wall_ns,
            next_incident_id: AtomicU64::new(1),
            enabled: true,
        });
        let worker_inner = Arc::clone(&inner);
        let worker = thread::Builder::new()
            .name(format!("yumedisk-diagnostic-{}", component))
            .spawn(move || run_diagnostic_worker(worker_inner, file))
            .expect("network diagnostic worker should start");
        Self {
            inner,
            worker: Mutex::new(Some(worker)),
        }
    }

    fn disabled(origin: Instant, origin_wall_ns: i128) -> Self {
        Self {
            inner: Arc::new(DiagnosticInner {
                state: Mutex::new(DiagnosticState {
                    events: VecDeque::new(),
                    closed: true,
                    flush_requested: 0,
                    flushed: 0,
                }),
                ready: Condvar::new(),
                origin,
                origin_wall_ns,
                next_incident_id: AtomicU64::new(1),
                enabled: false,
            }),
            worker: Mutex::new(None),
        }
    }

    pub(crate) fn recorder(&self) -> DiagnosticRecorder {
        DiagnosticRecorder {
            inner: Arc::clone(&self.inner),
        }
    }

    pub(crate) fn shutdown(&self) {
        if !self.inner.enabled {
            return;
        }
        {
            let mut state = self.inner.state.lock().expect("diagnostic state poisoned");
            state.closed = true;
            self.inner.ready.notify_all();
        }
        if let Some(worker) = self
            .worker
            .lock()
            .expect("diagnostic worker poisoned")
            .take()
        {
            let _ = worker.join();
        }
    }
}

impl Drop for DiagnosticController {
    fn drop(&mut self) {
        self.shutdown();
    }
}

impl DiagnosticRecorder {
    pub(crate) fn is_enabled(&self) -> bool {
        self.inner.enabled
    }

    pub(crate) fn begin_incident(&self, trigger: &str) -> u64 {
        if !self.is_enabled() {
            return 0;
        }
        let id = self.inner.next_incident_id.fetch_add(1, Ordering::Relaxed);
        self.record(
            id,
            "diagnostic",
            "incident_begin",
            format_args!("trigger={}", compact(trigger)),
        );
        id
    }

    pub(crate) fn end_incident(&self, incident_id: u64) {
        self.record(incident_id, "diagnostic", "incident_end", format_args!(""));
    }

    pub(crate) fn record_io_error(
        &self,
        incident_id: u64,
        api: &str,
        phase: &str,
        error: &std::io::Error,
    ) {
        let stack = capture_application_stack();
        self.record(
            incident_id,
            "transport",
            "io_return",
            format_args!(
                "api={} phase={} result=error raw_os_error={} error_kind={:?} error={} app_stack={}",
                api,
                phase,
                error.raw_os_error().map_or_else(|| "none".to_string(), |value| value.to_string()),
                error.kind(),
                compact(&error.to_string()),
                stack,
            ),
        );
    }

    pub(crate) fn record_transport_error(
        &self,
        incident_id: u64,
        api: &str,
        phase: &str,
        error: &str,
        raw_os_error: Option<i32>,
    ) {
        let stack = capture_application_stack();
        self.record(
            incident_id,
            "transport",
            "transport_error",
            format_args!(
                "api={} phase={} raw_os_error={} error={} app_stack={}",
                api,
                phase,
                raw_os_error.map_or_else(|| "none".to_string(), |value| value.to_string()),
                compact(error),
                stack,
            ),
        );
    }

    pub(crate) fn record_event(
        &self,
        incident_id: u64,
        layer: &str,
        event: &str,
        fields: impl std::fmt::Display,
    ) {
        self.record(incident_id, layer, event, format_args!("{}", fields));
    }

    pub(crate) fn flush_for_drop(&self, timeout: Duration) {
        if !self.is_enabled() {
            return;
        }
        let deadline = Instant::now() + timeout;
        let mut state = self.inner.state.lock().expect("diagnostic state poisoned");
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
                .expect("diagnostic state poisoned");
            state = next;
            if wait.timed_out() {
                break;
            }
        }
    }

    fn record(&self, incident_id: u64, layer: &str, event: &str, fields: std::fmt::Arguments<'_>) {
        if !self.is_enabled() {
            return;
        }
        let mono_ns = self.inner.origin.elapsed().as_nanos().min(u64::MAX as u128) as u64;
        let wall_ns = self
            .inner
            .origin_wall_ns
            .saturating_add(i128::from(mono_ns));
        let line = format!(
            "{} {} incident_id={} thread={:?} thread_name={} layer={} event={} {}",
            mono_ns,
            wall_ns,
            incident_id,
            thread::current().id(),
            thread::current().name().unwrap_or("unnamed"),
            compact(layer),
            compact(event),
            compact(&fields.to_string()),
        );
        let mut state = self.inner.state.lock().expect("diagnostic state poisoned");
        if state.closed {
            return;
        }
        if state.events.len() >= DIAGNOSTIC_RING_CAPACITY {
            state.events.pop_front();
        }
        let was_empty = state.events.is_empty();
        state.events.push_back(DiagnosticEvent { line });
        if was_empty {
            self.inner.ready.notify_one();
        }
    }
}

fn run_diagnostic_worker(inner: Arc<DiagnosticInner>, mut file: File) {
    let _ = writeln!(
        file,
        "# yumedisk-network-diagnostic version=1 origin_wall_unix_ns={} columns=mono_ns wall_unix_ns incident_id thread thread_name layer event fields",
        inner.origin_wall_ns
    );
    let _ = file.flush();

    loop {
        let mut events = Vec::with_capacity(128);
        let mut should_exit = false;
        let mut state = inner.state.lock().expect("diagnostic state poisoned");
        while state.events.is_empty() && !state.closed && state.flushed >= state.flush_requested {
            state = inner.ready.wait(state).expect("diagnostic state poisoned");
        }
        while events.len() < 128 {
            let Some(event) = state.events.pop_front() else {
                break;
            };
            events.push(event);
        }
        if state.closed && state.events.is_empty() {
            should_exit = true;
        }
        drop(state);

        for event in &events {
            let _ = writeln!(file, "{}", event.line);
        }
        if !events.is_empty() {
            let _ = file.flush();
        }

        let mut state = inner.state.lock().expect("diagnostic state poisoned");
        if state.events.is_empty() && state.flushed < state.flush_requested {
            state.flushed = state.flush_requested;
            inner.ready.notify_all();
        }
        drop(state);
        if should_exit {
            return;
        }
    }
}

fn open_diagnostic_file(path: &Path) -> std::io::Result<File> {
    if let Some(directory) = path.parent() {
        fs::create_dir_all(directory)?;
    }
    OpenOptions::new().create(true).append(true).open(path)
}

fn diagnostic_file_path(directory: &Path, component: &str, origin_wall_ns: i128) -> PathBuf {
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
        "network-diagnostic-{}-{}-{}.log",
        component,
        std::process::id(),
        origin_wall_ns
    ))
}

fn capture_application_stack() -> String {
    let stack = std::backtrace::Backtrace::force_capture().to_string();
    let stack = compact(&stack);
    stack.chars().take(4096).collect()
}

fn compact(value: &str) -> String {
    value
        .chars()
        .map(|ch| match ch {
            '\r' => '\\',
            '\n' => '\\',
            '\t' => ' ',
            _ => ch,
        })
        .collect::<String>()
}

fn unix_now_ns() -> i128 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos() as i128
}

#[cfg(test)]
mod tests {
    use super::DiagnosticController;
    use std::fs;
    use std::time::{SystemTime, UNIX_EPOCH};

    #[test]
    fn disabled_diagnostic_is_non_blocking() {
        let diagnostic = DiagnosticController::new(None, "test");
        let recorder = diagnostic.recorder();
        let incident = recorder.begin_incident("test");
        recorder.record_event(incident, "test", "event", "value=1");
        recorder.end_incident(incident);
        assert!(!recorder.is_enabled());
    }

    #[test]
    fn enabled_diagnostic_flushes_incident_events_to_a_file() {
        let suffix = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("system clock should be after unix epoch")
            .as_nanos();
        let directory = std::env::temp_dir().join(format!(
            "yumedisk-network-diagnostic-test-{}-{}",
            std::process::id(),
            suffix
        ));
        let controller = DiagnosticController::new(Some(&directory), "test");
        let recorder = controller.recorder();
        let incident = recorder.begin_incident("raw_os_error");
        recorder.record_event(incident, "transport", "io_return", "raw_os_error=997");
        recorder.end_incident(incident);
        recorder.flush_for_drop(std::time::Duration::from_secs(1));
        controller.shutdown();

        let path = fs::read_dir(&directory)
            .expect("diagnostic directory should exist")
            .next()
            .expect("diagnostic file should exist")
            .expect("diagnostic directory entry should be readable")
            .path();
        let contents = fs::read_to_string(path).expect("diagnostic file should be readable");
        assert!(contents.contains("incident_begin"));
        assert!(contents.contains("raw_os_error=997"));
        assert!(contents.contains("incident_end"));
        fs::remove_dir_all(directory).expect("diagnostic test directory should be removable");
    }
}
