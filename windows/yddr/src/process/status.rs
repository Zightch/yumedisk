use std::sync::Mutex;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ProcessObserverState {
    Stopped,
    Starting,
    Running,
    Stopping,
    Failed,
    Shutdown,
}

impl ProcessObserverState {
    const fn raw(self) -> u32 {
        match self {
            Self::Stopped => 0,
            Self::Starting => 1,
            Self::Running => 2,
            Self::Stopping => 3,
            Self::Failed => 4,
            Self::Shutdown => 5,
        }
    }

    const fn from_raw(raw: u32) -> Self {
        match raw {
            1 => Self::Starting,
            2 => Self::Running,
            3 => Self::Stopping,
            4 => Self::Failed,
            5 => Self::Shutdown,
            _ => Self::Stopped,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessObserverStatus {
    pub state: ProcessObserverState,
    pub generation: u64,
    pub samples_collected: u64,
    pub samples_emitted: u64,
    pub samples_unchanged: u64,
    pub sample_failures: u64,
    pub module_loads: u64,
    pub module_unloads: u64,
    pub active_modules: u64,
    pub module_failures: u64,
    pub last_system_error: u32,
    pub last_error: Option<String>,
}

pub(super) struct StatusCell {
    state: AtomicU32,
    generation: AtomicU64,
    samples_collected: AtomicU64,
    samples_emitted: AtomicU64,
    samples_unchanged: AtomicU64,
    sample_failures: AtomicU64,
    module_loads: AtomicU64,
    module_unloads: AtomicU64,
    active_modules: AtomicU64,
    module_failures: AtomicU64,
    last_system_error: AtomicU32,
    last_error: Mutex<Option<String>>,
}

impl Default for StatusCell {
    fn default() -> Self {
        Self {
            state: AtomicU32::new(ProcessObserverState::Stopped.raw()),
            generation: AtomicU64::new(0),
            samples_collected: AtomicU64::new(0),
            samples_emitted: AtomicU64::new(0),
            samples_unchanged: AtomicU64::new(0),
            sample_failures: AtomicU64::new(0),
            module_loads: AtomicU64::new(0),
            module_unloads: AtomicU64::new(0),
            active_modules: AtomicU64::new(0),
            module_failures: AtomicU64::new(0),
            last_system_error: AtomicU32::new(0),
            last_error: Mutex::new(None),
        }
    }
}

impl StatusCell {
    pub(super) fn begin(&self, generation: u64) {
        self.generation.store(generation, Ordering::Release);
        for counter in [
            &self.samples_collected,
            &self.samples_emitted,
            &self.samples_unchanged,
            &self.sample_failures,
            &self.module_loads,
            &self.module_unloads,
            &self.module_failures,
        ] {
            counter.store(0, Ordering::Relaxed);
        }
        self.active_modules.store(0, Ordering::Relaxed);
        self.last_system_error.store(0, Ordering::Relaxed);
        *self
            .last_error
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = None;
        self.set_state(ProcessObserverState::Starting);
    }

    pub(super) fn set_state(&self, state: ProcessObserverState) {
        self.state.store(state.raw(), Ordering::Release);
    }

    pub(super) fn lifecycle_failure(&self, message: String) {
        self.set_error(0, message);
        self.set_state(ProcessObserverState::Failed);
    }

    pub(super) fn collected(&self, emitted: bool) {
        self.samples_collected.fetch_add(1, Ordering::Relaxed);
        if emitted {
            self.samples_emitted.fetch_add(1, Ordering::Relaxed);
        } else {
            self.samples_unchanged.fetch_add(1, Ordering::Relaxed);
        }
    }

    pub(super) fn sample_failure(&self, system_error: u32, message: String) -> u64 {
        let occurrence = self.sample_failures.fetch_add(1, Ordering::Relaxed) + 1;
        self.set_error(system_error, message);
        occurrence
    }

    pub(super) fn module_failure(&self, system_error: u32, message: String) -> u64 {
        let occurrence = self.module_failures.fetch_add(1, Ordering::Relaxed) + 1;
        self.set_error(system_error, message);
        occurrence
    }

    pub(super) fn module_loaded(&self) {
        self.module_loads.fetch_add(1, Ordering::Relaxed);
    }

    pub(super) fn module_unloaded(&self) {
        self.module_unloads.fetch_add(1, Ordering::Relaxed);
    }

    pub(super) fn set_active_modules(&self, count: usize) {
        self.active_modules.store(count as u64, Ordering::Relaxed);
    }

    pub(super) fn snapshot(&self) -> ProcessObserverStatus {
        ProcessObserverStatus {
            state: ProcessObserverState::from_raw(self.state.load(Ordering::Acquire)),
            generation: self.generation.load(Ordering::Acquire),
            samples_collected: self.samples_collected.load(Ordering::Relaxed),
            samples_emitted: self.samples_emitted.load(Ordering::Relaxed),
            samples_unchanged: self.samples_unchanged.load(Ordering::Relaxed),
            sample_failures: self.sample_failures.load(Ordering::Relaxed),
            module_loads: self.module_loads.load(Ordering::Relaxed),
            module_unloads: self.module_unloads.load(Ordering::Relaxed),
            active_modules: self.active_modules.load(Ordering::Relaxed),
            module_failures: self.module_failures.load(Ordering::Relaxed),
            last_system_error: self.last_system_error.load(Ordering::Relaxed),
            last_error: self
                .last_error
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner)
                .clone(),
        }
    }

    fn set_error(&self, system_error: u32, message: String) {
        self.last_system_error
            .store(system_error, Ordering::Relaxed);
        *self
            .last_error
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = Some(message);
    }
}
