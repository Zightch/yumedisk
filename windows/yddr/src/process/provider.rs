use std::any::Any;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::mpsc;
use std::sync::mpsc::Receiver;
use std::sync::mpsc::RecvTimeoutError;
use std::thread;
use std::time::Instant;

use super::AllocationSampler;
use super::ProcessObserverConfig;
use super::ProcessObserverConfigError;
use super::sampler::StopSignal;
use super::sampler::WorkerExit;
use super::sampler::run_worker;
use super::status::StatusCell;
use crate::DiagnosticProvider;
use crate::DiagnosticProviderAvailability;
use crate::ProviderError;
use crate::ProviderSession;
use crate::process::ProcessObserverState;
use crate::process::ProcessObserverStatus;

const SAMPLER_THREAD_NAME: &str = "yumedisk-diagnostic-process-sampler";

type WorkerMain = fn(
    ProviderSession,
    ProcessObserverConfig,
    AllocationSampler,
    Arc<StatusCell>,
    Arc<StopSignal>,
    mpsc::SyncSender<()>,
) -> WorkerExit;

pub struct ProcessObserver {
    config: ProcessObserverConfig,
    allocations: AllocationSampler,
    status: Arc<StatusCell>,
    lifecycle: Mutex<Lifecycle>,
    worker_main: WorkerMain,
}

#[derive(Default)]
struct Lifecycle {
    worker: Option<Worker>,
    shutdown: bool,
}

struct Worker {
    generation: u64,
    stop: Arc<StopSignal>,
    completed: Receiver<WorkerExit>,
}

impl ProcessObserver {
    pub fn new(config: ProcessObserverConfig) -> Result<Self, ProcessObserverConfigError> {
        config.validate()?;
        Ok(Self {
            config,
            allocations: AllocationSampler::default(),
            status: Arc::new(StatusCell::default()),
            lifecycle: Mutex::new(Lifecycle::default()),
            worker_main: run_worker,
        })
    }

    #[cfg(test)]
    fn new_with_worker(
        config: ProcessObserverConfig,
        worker_main: WorkerMain,
    ) -> Result<Self, ProcessObserverConfigError> {
        let mut observer = Self::new(config)?;
        observer.worker_main = worker_main;
        Ok(observer)
    }

    pub fn status(&self) -> ProcessObserverStatus {
        self.status.snapshot()
    }

    pub fn allocation_sampler(&self) -> AllocationSampler {
        self.allocations.clone()
    }

    fn start_worker(
        &self,
        session: ProviderSession,
        deadline: Instant,
    ) -> Result<(), ProviderError> {
        let mut lifecycle = lock_unpoisoned(&self.lifecycle);
        if lifecycle.shutdown {
            return Err(ProviderError::new(
                "YDDR process observer has already shut down",
            ));
        }
        if let Some(worker) = lifecycle.worker.as_ref() {
            return Err(ProviderError::new(format!(
                "YDDR process observer worker for generation {} still requires cleanup",
                worker.generation
            )));
        }
        if Instant::now() >= deadline {
            return Err(ProviderError::new(
                "YDDR process observer start deadline expired",
            ));
        }

        let generation = session.info().generation;
        self.status.begin(generation);
        let stop = Arc::new(StopSignal::new());
        let (ready_sender, ready_receiver) = mpsc::sync_channel(1);
        let (completed_sender, completed_receiver) = mpsc::sync_channel(1);
        let config = self.config.clone();
        let allocations = self.allocations.clone();
        let worker_status = Arc::clone(&self.status);
        let worker_stop = Arc::clone(&stop);
        let worker_main = self.worker_main;
        let spawn = thread::Builder::new()
            .name(SAMPLER_THREAD_NAME.to_string())
            .spawn(move || {
                let exit = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    worker_main(
                        session,
                        config,
                        allocations,
                        Arc::clone(&worker_status),
                        worker_stop,
                        ready_sender,
                    )
                }))
                .unwrap_or_else(|panic| WorkerExit::Failed(describe_panic(panic)));
                if let WorkerExit::Failed(message) = &exit {
                    worker_status.lifecycle_failure(message.clone());
                }
                let _ = completed_sender.send(exit);
            });
        if let Err(error) = spawn {
            let message = format!("cannot spawn YDDR process sampler: {error}");
            self.status.lifecycle_failure(message.clone());
            return Err(ProviderError::new(message));
        }
        lifecycle.worker = Some(Worker {
            generation,
            stop,
            completed: completed_receiver,
        });

        match receive_before(&ready_receiver, deadline) {
            Ok(()) => {
                self.status.set_state(ProcessObserverState::Running);
                Ok(())
            }
            Err(WaitError::Timeout) => {
                lifecycle
                    .worker
                    .as_ref()
                    .expect("installed process worker")
                    .stop
                    .request();
                let message =
                    "YDDR process observer did not become ready before the lifecycle deadline";
                self.status.lifecycle_failure(message.to_string());
                Err(ProviderError::new(message))
            }
            Err(WaitError::Disconnected) => {
                let message = self.status.snapshot().last_error.unwrap_or_else(|| {
                    "YDDR process observer exited before reporting ready".to_string()
                });
                self.status.lifecycle_failure(message.clone());
                Err(ProviderError::new(message))
            }
        }
    }

    fn stop_worker(&self, deadline: Instant) -> Result<(), ProviderError> {
        let mut lifecycle = lock_unpoisoned(&self.lifecycle);
        let Some(worker) = lifecycle.worker.as_ref() else {
            if !lifecycle.shutdown {
                self.status.set_state(ProcessObserverState::Stopped);
            }
            return Ok(());
        };
        self.status.set_state(ProcessObserverState::Stopping);
        worker.stop.request();
        let result = receive_before(&worker.completed, deadline);
        match result {
            Ok(WorkerExit::Stopped) => {
                lifecycle.worker = None;
                self.status.set_state(ProcessObserverState::Stopped);
                Ok(())
            }
            Ok(WorkerExit::Failed(message)) => {
                lifecycle.worker = None;
                self.status.lifecycle_failure(message.clone());
                Err(ProviderError::new(message))
            }
            Err(WaitError::Disconnected) => {
                lifecycle.worker = None;
                let message = "YDDR process observer completion channel disconnected".to_string();
                self.status.lifecycle_failure(message.clone());
                Err(ProviderError::new(message))
            }
            Err(WaitError::Timeout) => {
                let message = format!(
                    "YDDR process observer generation {} did not stop before the lifecycle deadline",
                    worker.generation
                );
                self.status.lifecycle_failure(message.clone());
                Err(ProviderError::new(message))
            }
        }
    }
}

impl Default for ProcessObserver {
    fn default() -> Self {
        Self::new(ProcessObserverConfig::default()).expect("valid default process observer config")
    }
}

impl DiagnosticProvider for ProcessObserver {
    fn name(&self) -> &'static str {
        "process"
    }

    fn availability(&self) -> DiagnosticProviderAvailability {
        if cfg!(windows) {
            DiagnosticProviderAvailability::Available
        } else {
            DiagnosticProviderAvailability::Unavailable
        }
    }

    fn start(&self, session: ProviderSession, deadline: Instant) -> Result<(), ProviderError> {
        self.start_worker(session, deadline)
    }

    fn stop(&self, deadline: Instant) -> Result<(), ProviderError> {
        self.stop_worker(deadline)
    }

    fn shutdown(&self, deadline: Instant) -> Result<(), ProviderError> {
        {
            let lifecycle = lock_unpoisoned(&self.lifecycle);
            if lifecycle.shutdown {
                return Ok(());
            }
        }
        self.stop_worker(deadline)?;
        let mut lifecycle = lock_unpoisoned(&self.lifecycle);
        lifecycle.shutdown = true;
        self.status.set_state(ProcessObserverState::Shutdown);
        Ok(())
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum WaitError {
    Timeout,
    Disconnected,
}

fn receive_before<T>(receiver: &Receiver<T>, deadline: Instant) -> Result<T, WaitError> {
    let remaining = deadline
        .checked_duration_since(Instant::now())
        .ok_or(WaitError::Timeout)?;
    match receiver.recv_timeout(remaining) {
        Ok(value) => Ok(value),
        Err(RecvTimeoutError::Timeout) => Err(WaitError::Timeout),
        Err(RecvTimeoutError::Disconnected) => Err(WaitError::Disconnected),
    }
}

fn describe_panic(panic: Box<dyn Any + Send>) -> String {
    if let Some(message) = panic.downcast_ref::<&str>() {
        return format!("YDDR process sampler panicked: {message}");
    }
    if let Some(message) = panic.downcast_ref::<String>() {
        return format!("YDDR process sampler panicked: {message}");
    }
    "YDDR process sampler panicked with a non-string payload".to_string()
}

fn lock_unpoisoned<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}

#[cfg(all(test, windows))]
mod tests {
    use std::fs;
    use std::path::Path;
    use std::path::PathBuf;
    use std::sync::Arc;
    use std::sync::atomic::AtomicU64;
    use std::sync::atomic::Ordering;
    use std::time::Duration;
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    use super::*;
    use crate::DiagnosticHub;
    use crate::DiagnosticManagerConfig;
    use crate::DiagnosticProvider;
    use crate::DiagnosticSessionManager;
    use crate::DiagnosticState;
    use crate::ProcessEvent;
    use crate::decode_process_event;
    use crate::process_sample_flag;
    use crate::read_session;

    static NEXT_TEST_ROOT: AtomicU64 = AtomicU64::new(1);

    #[test]
    fn provider_emits_initial_and_final_resources_and_shuts_down_cleanly() {
        let root = TestRoot::new("process-provider");
        let config = ProcessObserverConfig::new(
            Duration::from_millis(20),
            Duration::from_millis(40),
            Duration::from_millis(100),
        )
        .expect("process config");
        let observer = Arc::new(ProcessObserver::new(config).expect("process observer"));
        let manager = manager(&root, Arc::clone(&observer), Duration::from_secs(2));

        let info = manager.start().expect("start process provider");
        assert_eq!(observer.status().state, ProcessObserverState::Running);
        assert!(observer.status().samples_collected >= 1);
        observer
            .allocation_sampler()
            .record_sampled_allocation(4 * 1024);
        manager.stop().expect("stop process provider");
        assert_eq!(observer.status().state, ProcessObserverState::Stopped);

        let readback = read_session(&info.directory).expect("read process session");
        let samples: Vec<_> = readback
            .event_files
            .iter()
            .flat_map(|file| file.events.iter())
            .filter_map(
                |event| match decode_process_event(event).expect("process event") {
                    Some(ProcessEvent::ResourceSample(sample)) => Some(*sample),
                    _ => None,
                },
            )
            .collect();
        assert!(
            samples
                .iter()
                .any(|sample| sample.flags & process_sample_flag::INITIAL != 0)
        );
        let final_sample = samples
            .iter()
            .find(|sample| sample.flags & process_sample_flag::FINAL != 0)
            .expect("final process sample");
        assert_eq!(final_sample.sampled_live_bytes, 4 * 1024);
        assert_ne!(
            final_sample.flags & process_sample_flag::EVENT_STACKS_ONLY,
            0
        );

        manager.shutdown().expect("shutdown process provider");
        assert_eq!(observer.status().state, ProcessObserverState::Shutdown);
    }

    #[test]
    fn start_timeout_keeps_worker_for_bounded_stop_retry() {
        let root = TestRoot::new("process-timeout");
        let config = ProcessObserverConfig::new(
            Duration::from_millis(20),
            Duration::from_millis(40),
            Duration::from_millis(100),
        )
        .expect("process config");
        let observer = Arc::new(
            ProcessObserver::new_with_worker(config, waits_for_stop_without_ready)
                .expect("test process observer"),
        );
        let manager = manager(&root, Arc::clone(&observer), Duration::from_millis(100));

        manager
            .start()
            .expect_err("worker must miss start deadline");
        assert_eq!(manager.status().state, DiagnosticState::Failed);
        assert_eq!(observer.status().state, ProcessObserverState::Failed);
        manager.stop().expect("retry must collect stopped worker");
        assert_eq!(manager.status().state, DiagnosticState::Stopped);
        assert_eq!(observer.status().state, ProcessObserverState::Stopped);
    }

    fn waits_for_stop_without_ready(
        _session: ProviderSession,
        _config: ProcessObserverConfig,
        _allocations: AllocationSampler,
        _status: Arc<StatusCell>,
        stop: Arc<StopSignal>,
        _ready: mpsc::SyncSender<()>,
    ) -> WorkerExit {
        let _ = stop.wait(Duration::from_secs(60));
        WorkerExit::Stopped
    }

    fn manager(
        root: &TestRoot,
        observer: Arc<ProcessObserver>,
        timeout: Duration,
    ) -> DiagnosticSessionManager {
        DiagnosticSessionManager::build(
            DiagnosticManagerConfig::new(root.path(), "process-provider-tests")
                .with_lifecycle_timeout(timeout),
            vec![observer as Arc<dyn DiagnosticProvider>],
            Arc::new(DiagnosticHub::new()),
        )
        .expect("build process provider manager")
    }

    struct TestRoot(PathBuf);

    impl TestRoot {
        fn new(label: &str) -> Self {
            let sequence = NEXT_TEST_ROOT.fetch_add(1, Ordering::Relaxed);
            let now = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .expect("test clock")
                .as_nanos();
            Self(std::env::temp_dir().join(format!(
                "yddr-{label}-{}-{now}-{sequence}",
                std::process::id()
            )))
        }

        fn path(&self) -> &Path {
            &self.0
        }
    }

    impl Drop for TestRoot {
        fn drop(&mut self) {
            if let Err(error) = fs::remove_dir_all(&self.0) {
                assert_eq!(error.kind(), std::io::ErrorKind::NotFound);
            }
        }
    }
}
