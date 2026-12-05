//! Diagnostic timing expectations.
//!
//! A component can declare "this wait should finish within N" and provide a
//! cheap non-blocking probe. While a diagnostic session is active, the process
//! sampler checks the registry at its normal cadence. An over-budget probe is
//! reported once through its callback; the callback decides whether to open an
//! incident or write a product event. Nothing here changes business behavior.

use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;
use std::sync::Arc;
use std::sync::LazyLock;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::Duration;

/// One probe reading. `active` false means the component is not currently
/// waiting; the framework resets its "already reported" state.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BudgetProbeState {
    pub active: bool,
    pub stage: u32,
    pub elapsed: Duration,
    pub values: [u64; 4],
}

impl BudgetProbeState {
    pub const fn idle() -> Self {
        Self {
            active: false,
            stage: 0,
            elapsed: Duration::ZERO,
            values: [0; 4],
        }
    }

    pub const fn waiting(stage: u32, elapsed: Duration, values: [u64; 4]) -> Self {
        Self {
            active: true,
            stage,
            elapsed,
            values,
        }
    }
}

/// Delivered once per over-budget window. `name` and `values` are whatever the
/// registering component supplied; YDDR does not interpret them.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BudgetProbeExpired {
    pub name: &'static str,
    pub stage: u32,
    pub elapsed: Duration,
    pub values: [u64; 4],
}

/// One registered probe as seen by diagnostic status. `active`, `stage` and
/// `elapsed` are a fresh, non-blocking probe reading; the expiry counters are
/// cumulative for the life of the registration.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BudgetProbeStatus {
    pub name: String,
    pub budget_ms: u64,
    pub active: bool,
    pub stage: u32,
    pub elapsed_ms: u64,
    pub expirations: u64,
    pub last_expired_stage: u32,
    pub last_expired_elapsed_ms: u64,
}

/// Registration, expiry and current-stage view of the process-global budget
/// probe registry.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct BudgetRegistryStatus {
    pub registered: usize,
    pub expirations: u64,
    pub probes: Vec<BudgetProbeStatus>,
}

type ProbeFn = dyn Fn() -> BudgetProbeState + Send + Sync + 'static;
type ExpiredFn = dyn Fn(BudgetProbeExpired) + Send + Sync + 'static;

struct ProbeEntry {
    id: u64,
    name: &'static str,
    budget: Duration,
    probe: Arc<ProbeFn>,
    on_expired: Arc<ExpiredFn>,
    reported: AtomicBool,
    expirations: AtomicU64,
    last_expired_stage: AtomicU32,
    last_expired_elapsed_ms: AtomicU64,
}

impl ProbeEntry {
    fn check(&self) {
        let state = match catch_unwind(AssertUnwindSafe(|| (self.probe)())) {
            Ok(state) => state,
            Err(_) => {
                // A broken probe must not take down the sampler.
                self.reported.store(false, Ordering::Release);
                return;
            }
        };

        if !state.active {
            self.reported.store(false, Ordering::Release);
            return;
        }

        if state.elapsed <= self.budget {
            self.reported.store(false, Ordering::Release);
            return;
        }

        if self.reported.swap(true, Ordering::AcqRel) {
            return;
        }

        let expired = BudgetProbeExpired {
            name: self.name,
            stage: state.stage,
            elapsed: state.elapsed,
            values: state.values,
        };
        self.expirations.fetch_add(1, Ordering::Relaxed);
        self.last_expired_stage.store(state.stage, Ordering::Relaxed);
        self.last_expired_elapsed_ms
            .store(duration_millis(state.elapsed), Ordering::Relaxed);
        let callback = Arc::clone(&self.on_expired);
        let _ = catch_unwind(AssertUnwindSafe(|| callback(expired)));
    }

    fn snapshot(&self) -> BudgetProbeStatus {
        let state = catch_unwind(AssertUnwindSafe(|| (self.probe)()))
            .unwrap_or_else(|_| BudgetProbeState::idle());
        BudgetProbeStatus {
            name: self.name.to_string(),
            budget_ms: duration_millis(self.budget),
            active: state.active,
            stage: state.stage,
            elapsed_ms: duration_millis(state.elapsed),
            expirations: self.expirations.load(Ordering::Relaxed),
            last_expired_stage: self.last_expired_stage.load(Ordering::Relaxed),
            last_expired_elapsed_ms: self.last_expired_elapsed_ms.load(Ordering::Relaxed),
        }
    }
}

fn duration_millis(duration: Duration) -> u64 {
    u64::try_from(duration.as_millis()).unwrap_or(u64::MAX)
}

/// Testable registry. The process sampler uses [`global()`].
pub(crate) struct BudgetRegistry {
    entries: Mutex<Vec<Arc<ProbeEntry>>>,
    next_id: AtomicU64,
}

impl BudgetRegistry {
    pub(crate) fn new() -> Self {
        Self {
            entries: Mutex::new(Vec::new()),
            next_id: AtomicU64::new(1),
        }
    }

    pub(crate) fn register(
        &self,
        name: &'static str,
        budget: Duration,
        probe: impl Fn() -> BudgetProbeState + Send + Sync + 'static,
        on_expired: impl Fn(BudgetProbeExpired) + Send + Sync + 'static,
    ) -> u64 {
        let id = self.next_id.fetch_add(1, Ordering::Relaxed);
        let entry = Arc::new(ProbeEntry {
            id,
            name,
            budget,
            probe: Arc::new(probe),
            on_expired: Arc::new(on_expired),
            reported: AtomicBool::new(false),
            expirations: AtomicU64::new(0),
            last_expired_stage: AtomicU32::new(0),
            last_expired_elapsed_ms: AtomicU64::new(0),
        });
        self.entries
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .push(entry);
        id
    }

    pub(crate) fn unregister(&self, id: u64) {
        self.entries
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .retain(|entry| entry.id != id);
    }

    #[cfg(test)]
    pub(crate) fn count(&self) -> usize {
        self.entries
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .len()
    }

    /// Runs every registered probe once. Callers must only call this while a
    /// diagnostic session is active; the probes themselves must be bounded and
    /// non-blocking.
    pub(crate) fn check(&self) {
        let entries = self
            .entries
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        for entry in entries {
            entry.check();
        }
    }

    /// Diagnostic snapshot of the registry. Runs each probe once; probes must
    /// stay cheap and non-blocking, so this is safe to call from status paths.
    pub(crate) fn status(&self) -> BudgetRegistryStatus {
        let entries = self
            .entries
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        let probes = entries
            .iter()
            .map(|entry| entry.snapshot())
            .collect::<Vec<_>>();
        BudgetRegistryStatus {
            registered: probes.len(),
            expirations: probes.iter().map(|probe| probe.expirations).sum(),
            probes,
        }
    }
}

static GLOBAL_REGISTRY: LazyLock<BudgetRegistry> = LazyLock::new(BudgetRegistry::new);

pub(crate) fn global() -> &'static BudgetRegistry {
    &GLOBAL_REGISTRY
}

pub(crate) fn global_status() -> BudgetRegistryStatus {
    global().status()
}

/// Opaque registration token returned by [`register_budget_probe`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BudgetProbeRegistration {
    id: u64,
}

impl BudgetProbeRegistration {
    pub fn unregister(self) {
        global().unregister(self.id);
    }

    pub fn id(self) -> u64 {
        self.id
    }
}

/// Register a named timing expectation for diagnostic use.
///
/// `probe` runs on the process sampler thread and must be cheap and
/// non-blocking. `on_expired` runs once per over-budget window and should
/// record the product event/incident; it must not block the sampler.
pub fn register_budget_probe(
    name: &'static str,
    budget: Duration,
    probe: impl Fn() -> BudgetProbeState + Send + Sync + 'static,
    on_expired: impl Fn(BudgetProbeExpired) + Send + Sync + 'static,
) -> BudgetProbeRegistration {
    let id = global().register(name, budget, probe, on_expired);
    BudgetProbeRegistration { id }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicUsize;

    #[test]
    fn under_budget_does_not_report() {
        let registry = BudgetRegistry::new();
        let reports = Arc::new(AtomicUsize::new(0));
        let reports_clone = Arc::clone(&reports);
        let budget = Duration::from_secs(5);
        registry.register(
            "wait",
            budget,
            || BudgetProbeState::waiting(1, Duration::from_secs(4), [0; 4]),
            move |_| {
                reports_clone.fetch_add(1, Ordering::AcqRel);
            },
        );
        registry.check();
        assert_eq!(reports.load(Ordering::Acquire), 0);
    }

    #[test]
    fn over_budget_reports_once_per_window() {
        let registry = BudgetRegistry::new();
        let reports = Arc::new(AtomicUsize::new(0));
        let reports_clone = Arc::clone(&reports);
        let active = Arc::new(AtomicBool::new(true));
        let active_clone = Arc::clone(&active);
        registry.register(
            "wait",
            Duration::from_secs(1),
            move || {
                if active_clone.load(Ordering::Acquire) {
                    BudgetProbeState::waiting(2, Duration::from_secs(2), [7, 8, 9, 10])
                } else {
                    BudgetProbeState::idle()
                }
            },
            move |expired| {
                assert_eq!(expired.name, "wait");
                assert_eq!(expired.stage, 2);
                assert_eq!(expired.values, [7, 8, 9, 10]);
                reports_clone.fetch_add(1, Ordering::AcqRel);
            },
        );

        registry.check();
        registry.check();
        assert_eq!(reports.load(Ordering::Acquire), 1);

        active.store(false, Ordering::Release);
        registry.check();
        active.store(true, Ordering::Release);
        registry.check();
        assert_eq!(reports.load(Ordering::Acquire), 2);
    }

    #[test]
    fn unregister_stops_checks() {
        let registry = BudgetRegistry::new();
        let reports = Arc::new(AtomicUsize::new(0));
        let reports_clone = Arc::clone(&reports);
        let id = registry.register(
            "wait",
            Duration::ZERO,
            || BudgetProbeState::waiting(1, Duration::from_millis(1), [0; 4]),
            move |_| {
                reports_clone.fetch_add(1, Ordering::AcqRel);
            },
        );
        registry.check();
        assert_eq!(reports.load(Ordering::Acquire), 1);
        registry.unregister(id);
        registry.check();
        assert_eq!(reports.load(Ordering::Acquire), 1);
        assert_eq!(registry.count(), 0);
    }

    #[test]
    fn panicking_probe_does_not_break_the_registry() {
        let registry = BudgetRegistry::new();
        let reports = Arc::new(AtomicUsize::new(0));
        let reports_first = Arc::clone(&reports);
        let reports_second = Arc::clone(&reports);
        registry.register(
            "broken",
            Duration::ZERO,
            || panic!("probe panic"),
            move |_| {
                reports_first.fetch_add(1, Ordering::AcqRel);
            },
        );
        registry.register(
            "good",
            Duration::ZERO,
            || BudgetProbeState::waiting(3, Duration::from_millis(1), [0; 4]),
            move |_| {
                reports_second.fetch_add(1, Ordering::AcqRel);
            },
        );
        registry.check();
        assert_eq!(reports.load(Ordering::Acquire), 1);
    }
}
