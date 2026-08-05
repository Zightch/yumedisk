use std::fmt;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::Weak;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Instant;

use crossbeam_channel::Receiver;
use crossbeam_channel::RecvTimeoutError;
use crossbeam_channel::Sender;
use crossbeam_channel::TrySendError;

use super::IncidentActivation;
use super::IncidentActivationNotice;
use super::IncidentCloseReason;
use super::IncidentCoordinatorStatus;
use super::IncidentFinalization;
use super::IncidentTrigger;
use super::IncidentWorkerState;
use super::SnapshotCapture;
use super::SnapshotProviderRegistration;
use super::SnapshotRegistrationError;
use super::SnapshotRequestContext;
use super::registry::SnapshotRegistry;
use super::worker::WorkerCommand;
use super::worker::WorkerExit;
use super::worker::run_worker;
use crate::DiagnosticProvider;
use crate::EventHeader;
use crate::ProviderError;
use crate::ProviderSession;
use crate::RecordOutcome;
use crate::runtime::identity::next_runtime_id;
use crate::runtime::metadata::current_monotonic_ticks;
use crate::schema::incident_flag;
use crate::schema::provider;

const NORMAL_COMMAND_CAPACITY: usize = 16;
const FINAL_COMMAND_CAPACITY: usize = 1;
const WORKER_THREAD_NAME: &str = "yumedisk-diagnostic-incident";

type ActivationSink = dyn Fn(IncidentActivationNotice) -> bool + Send + Sync + 'static;

#[derive(Clone)]
pub(crate) struct IncidentCoordinator {
    inner: Arc<Inner>,
}

struct Inner {
    registry: Arc<SnapshotRegistry>,
    active_generation: AtomicU64,
    clock_frequency: AtomicU64,
    accepting_triggers: AtomicBool,
    active_incident_id: AtomicU64,
    active_until_ticks: AtomicU64,
    incident: Mutex<Option<ActiveIncident>>,
    counter_incident_id: AtomicU64,
    product_events: AtomicU64,
    winapi_events: AtomicU64,
    process_events: AtomicU64,
    snapshot_requested_for_incident: AtomicU32,
    snapshot_captured_for_incident: AtomicU32,
    snapshot_unavailable_for_incident: AtomicU32,
    snapshot_failed_for_incident: AtomicU32,
    snapshot_dropped_for_incident: AtomicU32,
    lifecycle: Mutex<Lifecycle>,
    activation_sinks: Mutex<Vec<RegisteredActivationSink>>,
    next_activation_registration: AtomicU64,
    incidents_started: AtomicU64,
    incident_triggers_joined: AtomicU64,
    snapshots_requested: AtomicU64,
    snapshots_captured: AtomicU64,
    snapshots_unavailable: AtomicU64,
    snapshots_failed: AtomicU64,
    snapshots_dropped: AtomicU64,
    summaries_written: AtomicU64,
    activation_notifications_dropped: AtomicU64,
    worker_state: AtomicU8,
}

struct ActiveIncident {
    generation: u64,
    incident_id: u64,
    kind: u32,
    severity: crate::IncidentSeverity,
    started_ticks: u64,
    until_ticks: u64,
    trigger_count: u32,
    trigger_flags: u32,
}

#[derive(Default)]
struct Lifecycle {
    worker: Option<Worker>,
    shutdown: bool,
}

struct Worker {
    generation: u64,
    normal: Sender<WorkerCommand>,
    final_command: Sender<WorkerCommand>,
    completed: Receiver<WorkerExit>,
    stop_requested: bool,
}

struct RegisteredActivationSink {
    registration_id: u64,
    callback: Arc<ActivationSink>,
}

impl IncidentCoordinator {
    pub(crate) fn new() -> Self {
        Self {
            inner: Arc::new(Inner {
                registry: Arc::new(SnapshotRegistry::default()),
                active_generation: AtomicU64::new(0),
                clock_frequency: AtomicU64::new(1),
                accepting_triggers: AtomicBool::new(false),
                active_incident_id: AtomicU64::new(0),
                active_until_ticks: AtomicU64::new(0),
                incident: Mutex::new(None),
                counter_incident_id: AtomicU64::new(0),
                product_events: AtomicU64::new(0),
                winapi_events: AtomicU64::new(0),
                process_events: AtomicU64::new(0),
                snapshot_requested_for_incident: AtomicU32::new(0),
                snapshot_captured_for_incident: AtomicU32::new(0),
                snapshot_unavailable_for_incident: AtomicU32::new(0),
                snapshot_failed_for_incident: AtomicU32::new(0),
                snapshot_dropped_for_incident: AtomicU32::new(0),
                lifecycle: Mutex::new(Lifecycle::default()),
                activation_sinks: Mutex::new(Vec::new()),
                next_activation_registration: AtomicU64::new(1),
                incidents_started: AtomicU64::new(0),
                incident_triggers_joined: AtomicU64::new(0),
                snapshots_requested: AtomicU64::new(0),
                snapshots_captured: AtomicU64::new(0),
                snapshots_unavailable: AtomicU64::new(0),
                snapshots_failed: AtomicU64::new(0),
                snapshots_dropped: AtomicU64::new(0),
                summaries_written: AtomicU64::new(0),
                activation_notifications_dropped: AtomicU64::new(0),
                worker_state: AtomicU8::new(worker_state_raw(IncidentWorkerState::Stopped)),
            }),
        }
    }

    pub(crate) fn activate(
        &self,
        generation: u64,
        now_ticks: u64,
        trigger: IncidentTrigger,
    ) -> IncidentActivation {
        if generation == 0
            || generation != self.inner.active_generation.load(Ordering::Acquire)
            || !self.inner.accepting_triggers.load(Ordering::Acquire)
        {
            return IncidentActivation::disabled();
        }

        let mut expired = None;
        let activation = {
            let mut current = lock_unpoisoned(&self.inner.incident);
            if let Some(active) = current.as_mut() {
                if active.generation == generation && now_ticks < active.until_ticks {
                    active.trigger_count = active.trigger_count.saturating_add(1);
                    active.trigger_flags |= trigger.source_flag;
                    self.inner
                        .incident_triggers_joined
                        .fetch_add(1, Ordering::Relaxed);
                    return IncidentActivation {
                        generation,
                        incident_id: active.incident_id,
                        until_ticks: active.until_ticks,
                        boundary_flag: incident_flag::JOIN,
                        started: false,
                    };
                }
                expired = current.take().map(|incident| {
                    self.finalization_from(incident, now_ticks, IncidentCloseReason::Replaced)
                });
            }

            self.reset_active_counters();
            let incident_id = next_runtime_id();
            let until_ticks = now_ticks.saturating_add(self.incident_window_ticks());
            *current = Some(ActiveIncident {
                generation,
                incident_id,
                kind: trigger.kind,
                severity: trigger.severity,
                started_ticks: now_ticks,
                until_ticks,
                trigger_count: 1,
                trigger_flags: trigger.source_flag,
            });
            self.inner
                .active_until_ticks
                .store(until_ticks, Ordering::Release);
            self.inner
                .active_incident_id
                .store(incident_id, Ordering::Release);
            self.inner
                .counter_incident_id
                .store(incident_id, Ordering::Release);
            self.inner.incidents_started.fetch_add(1, Ordering::Relaxed);
            IncidentActivation {
                generation,
                incident_id,
                until_ticks,
                boundary_flag: incident_flag::START,
                started: true,
            }
        };

        if let Some(expired) = expired {
            self.enqueue_normal(WorkerCommand::Finalize(expired));
        }
        self.notify_activation(activation);
        activation
    }

    pub(crate) fn request_start_snapshot(&self, activation: IncidentActivation) {
        if !activation.started || activation.incident_id == 0 {
            return;
        }
        self.enqueue_normal(WorkerCommand::CaptureStart {
            generation: activation.generation,
            incident_id: activation.incident_id,
        });
    }

    pub(crate) fn active_incident_id(&self, generation: u64, ticks: u64) -> u64 {
        if generation == 0 || generation != self.inner.active_generation.load(Ordering::Acquire) {
            return 0;
        }
        let incident_id = self.inner.active_incident_id.load(Ordering::Acquire);
        let until = self.inner.active_until_ticks.load(Ordering::Acquire);
        if incident_id != 0 && ticks < until {
            incident_id
        } else {
            0
        }
    }

    pub(crate) fn attach_active_incident(&self, header: &mut EventHeader) {
        if header.incident_id != 0 {
            return;
        }
        let ticks = if header.monotonic_ticks == 0 {
            current_monotonic_ticks()
        } else {
            header.monotonic_ticks
        };
        header.incident_id = self.active_incident_id(header.session_generation, ticks);
    }

    pub(crate) fn observe_recorded_event(&self, header: &EventHeader, outcome: RecordOutcome) {
        if !matches!(outcome, RecordOutcome::Queued { .. }) || header.incident_id == 0 {
            return;
        }
        if self.inner.counter_incident_id.load(Ordering::Acquire) != header.incident_id {
            return;
        }
        let counter = match header.provider_id {
            provider::PRODUCT => &self.inner.product_events,
            provider::WINAPI => &self.inner.winapi_events,
            provider::PROCESS => &self.inner.process_events,
            _ => return,
        };
        counter.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn observe_capture(&self, incident_id: u64, counts: super::CaptureCounts) {
        self.inner
            .snapshots_requested
            .fetch_add(u64::from(counts.requested), Ordering::Relaxed);
        self.inner
            .snapshots_captured
            .fetch_add(u64::from(counts.captured), Ordering::Relaxed);
        self.inner
            .snapshots_unavailable
            .fetch_add(u64::from(counts.unavailable), Ordering::Relaxed);
        self.inner
            .snapshots_failed
            .fetch_add(u64::from(counts.failed), Ordering::Relaxed);
        self.inner
            .snapshots_dropped
            .fetch_add(u64::from(counts.dropped), Ordering::Relaxed);
        if incident_id == 0 || self.inner.counter_incident_id.load(Ordering::Acquire) != incident_id
        {
            return;
        }
        self.inner
            .snapshot_requested_for_incident
            .fetch_add(counts.requested, Ordering::Relaxed);
        self.inner
            .snapshot_captured_for_incident
            .fetch_add(counts.captured, Ordering::Relaxed);
        self.inner
            .snapshot_unavailable_for_incident
            .fetch_add(counts.unavailable, Ordering::Relaxed);
        self.inner
            .snapshot_failed_for_incident
            .fetch_add(counts.failed, Ordering::Relaxed);
        self.inner
            .snapshot_dropped_for_incident
            .fetch_add(counts.dropped, Ordering::Relaxed);
    }

    pub(crate) fn summary_written(&self, outcome: RecordOutcome) {
        if matches!(outcome, RecordOutcome::Queued { .. }) {
            self.inner.summaries_written.fetch_add(1, Ordering::Relaxed);
        }
    }

    pub(crate) fn take_expired(&self, now_ticks: u64) -> Option<IncidentFinalization> {
        let mut current = lock_unpoisoned(&self.inner.incident);
        let active = current.as_ref()?;
        if now_ticks < active.until_ticks {
            return None;
        }
        let active = current.take().expect("checked active incident");
        Some(self.finalization_from(active, now_ticks, IncidentCloseReason::WindowElapsed))
    }

    pub(crate) fn register_snapshot_provider<F>(
        &self,
        source_id: u32,
        snapshot_kind: u32,
        callback: F,
    ) -> Result<SnapshotProviderRegistration, SnapshotRegistrationError>
    where
        F: Fn(SnapshotRequestContext) -> SnapshotCapture + Send + Sync + 'static,
    {
        self.inner
            .registry
            .register(source_id, snapshot_kind, callback)
    }

    pub(crate) fn snapshot_providers(&self) -> Vec<super::registry::RegisteredSnapshotProvider> {
        self.inner.registry.providers()
    }

    pub(crate) fn register_activation_sink(
        &self,
        callback: Arc<ActivationSink>,
    ) -> IncidentActivationRegistration {
        let registration_id = next_nonzero(&self.inner.next_activation_registration);
        lock_unpoisoned(&self.inner.activation_sinks).push(RegisteredActivationSink {
            registration_id,
            callback,
        });
        IncidentActivationRegistration {
            coordinator: Arc::downgrade(&self.inner),
            registration_id,
        }
    }

    pub(crate) fn status(&self) -> IncidentCoordinatorStatus {
        IncidentCoordinatorStatus {
            generation: self.inner.active_generation.load(Ordering::Acquire),
            active_incident_id: self.inner.active_incident_id.load(Ordering::Acquire),
            active_until_ticks: self.inner.active_until_ticks.load(Ordering::Acquire),
            incidents_started: self.inner.incidents_started.load(Ordering::Relaxed),
            incident_triggers_joined: self.inner.incident_triggers_joined.load(Ordering::Relaxed),
            snapshots_requested: self.inner.snapshots_requested.load(Ordering::Relaxed),
            snapshots_captured: self.inner.snapshots_captured.load(Ordering::Relaxed),
            snapshots_unavailable: self.inner.snapshots_unavailable.load(Ordering::Relaxed),
            snapshots_failed: self.inner.snapshots_failed.load(Ordering::Relaxed),
            snapshots_dropped: self.inner.snapshots_dropped.load(Ordering::Relaxed),
            summaries_written: self.inner.summaries_written.load(Ordering::Relaxed),
            registered_snapshot_providers: self.inner.registry.len() as u32,
            worker_state: worker_state_from_raw(self.inner.worker_state.load(Ordering::Acquire)),
            activation_notifications_dropped: self
                .inner
                .activation_notifications_dropped
                .load(Ordering::Relaxed),
        }
    }

    pub(crate) fn clock_frequency(&self) -> u64 {
        self.inner.clock_frequency.load(Ordering::Acquire).max(1)
    }

    fn start_worker(
        &self,
        session: ProviderSession,
        deadline: Instant,
    ) -> Result<(), ProviderError> {
        let mut lifecycle = lock_unpoisoned(&self.inner.lifecycle);
        if lifecycle.shutdown {
            return Err(ProviderError::new(
                "YDDR incident coordinator has already shut down",
            ));
        }
        if let Some(worker) = lifecycle.worker.as_ref() {
            return Err(ProviderError::new(format!(
                "YDDR incident worker for generation {} still requires cleanup",
                worker.generation
            )));
        }
        if Instant::now() >= deadline {
            return Err(ProviderError::new(
                "YDDR incident coordinator start deadline expired",
            ));
        }

        let generation = session.info().generation;
        self.inner
            .active_generation
            .store(generation, Ordering::Release);
        self.inner
            .clock_frequency
            .store(session.info().clock.frequency_hz.max(1), Ordering::Release);
        self.inner.accepting_triggers.store(true, Ordering::Release);
        self.inner.worker_state.store(
            worker_state_raw(IncidentWorkerState::Starting),
            Ordering::Release,
        );
        self.clear_active_incident();

        let (normal_sender, normal_receiver) = crossbeam_channel::bounded(NORMAL_COMMAND_CAPACITY);
        let (final_sender, final_receiver) = crossbeam_channel::bounded(FINAL_COMMAND_CAPACITY);
        let (ready_sender, ready_receiver) = crossbeam_channel::bounded(1);
        let (completed_sender, completed_receiver) = crossbeam_channel::bounded(1);
        let coordinator = self.clone();
        thread::Builder::new()
            .name(WORKER_THREAD_NAME.to_string())
            .spawn(move || {
                let exit = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    run_worker(
                        coordinator.clone(),
                        session,
                        normal_receiver,
                        final_receiver,
                        ready_sender,
                    )
                }))
                .unwrap_or_else(|panic| WorkerExit::Failed(describe_panic(panic)));
                if matches!(exit, WorkerExit::Failed(_)) {
                    coordinator.inner.worker_state.store(
                        worker_state_raw(IncidentWorkerState::Failed),
                        Ordering::Release,
                    );
                }
                let _ = completed_sender.send(exit);
            })
            .map_err(|error| {
                self.inner
                    .accepting_triggers
                    .store(false, Ordering::Release);
                self.inner.active_generation.store(0, Ordering::Release);
                self.inner.worker_state.store(
                    worker_state_raw(IncidentWorkerState::Failed),
                    Ordering::Release,
                );
                ProviderError::new(format!("cannot spawn YDDR incident worker: {error}"))
            })?;
        lifecycle.worker = Some(Worker {
            generation,
            normal: normal_sender,
            final_command: final_sender,
            completed: completed_receiver,
            stop_requested: false,
        });

        receive_before(&ready_receiver, deadline).map_err(|message| {
            self.inner.worker_state.store(
                worker_state_raw(IncidentWorkerState::Failed),
                Ordering::Release,
            );
            ProviderError::new(message)
        })?;
        self.inner.worker_state.store(
            worker_state_raw(IncidentWorkerState::Running),
            Ordering::Release,
        );
        Ok(())
    }

    fn stop_worker(&self, deadline: Instant) -> Result<(), ProviderError> {
        let mut lifecycle = lock_unpoisoned(&self.inner.lifecycle);
        let Some(worker) = lifecycle.worker.as_mut() else {
            self.inner
                .accepting_triggers
                .store(false, Ordering::Release);
            self.inner.active_generation.store(0, Ordering::Release);
            self.clear_active_incident();
            if !lifecycle.shutdown {
                self.inner.worker_state.store(
                    worker_state_raw(IncidentWorkerState::Stopped),
                    Ordering::Release,
                );
            }
            return Ok(());
        };

        self.inner
            .accepting_triggers
            .store(false, Ordering::Release);
        self.inner.worker_state.store(
            worker_state_raw(IncidentWorkerState::Stopping),
            Ordering::Release,
        );
        if !worker.stop_requested {
            let active = self.take_active_for_stop();
            match worker
                .final_command
                .try_send(WorkerCommand::Stop { active })
            {
                Ok(()) => worker.stop_requested = true,
                Err(TrySendError::Full(_)) => {
                    return Err(ProviderError::new(
                        "YDDR incident final command reserve is unexpectedly full",
                    ));
                }
                Err(TrySendError::Disconnected(_)) => {
                    return Err(ProviderError::new(
                        "YDDR incident worker final command channel disconnected",
                    ));
                }
            }
        }

        match receive_before(&worker.completed, deadline) {
            Ok(WorkerExit::Stopped) => {
                lifecycle.worker = None;
                self.inner.active_generation.store(0, Ordering::Release);
                self.inner.worker_state.store(
                    worker_state_raw(IncidentWorkerState::Stopped),
                    Ordering::Release,
                );
                Ok(())
            }
            Ok(WorkerExit::Failed(message)) => {
                lifecycle.worker = None;
                self.inner.active_generation.store(0, Ordering::Release);
                self.inner.worker_state.store(
                    worker_state_raw(IncidentWorkerState::Failed),
                    Ordering::Release,
                );
                Err(ProviderError::new(message))
            }
            Err(message) => Err(ProviderError::new(message)),
        }
    }

    fn enqueue_normal(&self, command: WorkerCommand) {
        let lifecycle = match self.inner.lifecycle.try_lock() {
            Ok(lifecycle) => lifecycle,
            Err(TryLockError::WouldBlock) => {
                self.inner.snapshots_dropped.fetch_add(1, Ordering::Relaxed);
                self.inner
                    .snapshot_dropped_for_incident
                    .fetch_add(1, Ordering::Relaxed);
                return;
            }
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };
        let Some(worker) = lifecycle.worker.as_ref() else {
            self.inner.snapshots_dropped.fetch_add(1, Ordering::Relaxed);
            return;
        };
        if worker.normal.try_send(command).is_err() {
            self.inner.snapshots_dropped.fetch_add(1, Ordering::Relaxed);
            self.inner
                .snapshot_dropped_for_incident
                .fetch_add(1, Ordering::Relaxed);
        }
    }

    fn take_active_for_stop(&self) -> Option<IncidentFinalization> {
        let mut current = lock_unpoisoned(&self.inner.incident);
        current.take().map(|active| {
            self.finalization_from(
                active,
                current_monotonic_ticks(),
                IncidentCloseReason::SessionStopped,
            )
        })
    }

    fn finalization_from(
        &self,
        active: ActiveIncident,
        ended_ticks: u64,
        close_reason: IncidentCloseReason,
    ) -> IncidentFinalization {
        self.inner.active_incident_id.store(0, Ordering::Release);
        self.inner.active_until_ticks.store(0, Ordering::Release);
        self.inner.counter_incident_id.store(0, Ordering::Release);
        IncidentFinalization {
            generation: active.generation,
            incident_id: active.incident_id,
            kind: active.kind,
            severity: active.severity,
            started_ticks: active.started_ticks,
            ended_ticks,
            trigger_count: active.trigger_count,
            trigger_flags: active.trigger_flags,
            close_reason,
            product_events: self.inner.product_events.swap(0, Ordering::AcqRel),
            winapi_events: self.inner.winapi_events.swap(0, Ordering::AcqRel),
            process_events: self.inner.process_events.swap(0, Ordering::AcqRel),
            snapshot_requested: self
                .inner
                .snapshot_requested_for_incident
                .swap(0, Ordering::AcqRel),
            snapshot_captured: self
                .inner
                .snapshot_captured_for_incident
                .swap(0, Ordering::AcqRel),
            snapshot_unavailable: self
                .inner
                .snapshot_unavailable_for_incident
                .swap(0, Ordering::AcqRel),
            snapshot_failed: self
                .inner
                .snapshot_failed_for_incident
                .swap(0, Ordering::AcqRel),
            snapshot_dropped: self
                .inner
                .snapshot_dropped_for_incident
                .swap(0, Ordering::AcqRel),
        }
    }

    fn reset_active_counters(&self) {
        self.inner.counter_incident_id.store(0, Ordering::Release);
        self.inner.product_events.store(0, Ordering::Relaxed);
        self.inner.winapi_events.store(0, Ordering::Relaxed);
        self.inner.process_events.store(0, Ordering::Relaxed);
        self.inner
            .snapshot_requested_for_incident
            .store(0, Ordering::Relaxed);
        self.inner
            .snapshot_captured_for_incident
            .store(0, Ordering::Relaxed);
        self.inner
            .snapshot_unavailable_for_incident
            .store(0, Ordering::Relaxed);
        self.inner
            .snapshot_failed_for_incident
            .store(0, Ordering::Relaxed);
        self.inner
            .snapshot_dropped_for_incident
            .store(0, Ordering::Relaxed);
    }

    fn clear_active_incident(&self) {
        *lock_unpoisoned(&self.inner.incident) = None;
        self.inner.active_incident_id.store(0, Ordering::Release);
        self.inner.active_until_ticks.store(0, Ordering::Release);
        self.reset_active_counters();
    }

    fn notify_activation(&self, activation: IncidentActivation) {
        let sinks = match self.inner.activation_sinks.try_lock() {
            Ok(sinks) => sinks
                .iter()
                .map(|sink| Arc::clone(&sink.callback))
                .collect::<Vec<_>>(),
            Err(_) => {
                self.inner
                    .activation_notifications_dropped
                    .fetch_add(1, Ordering::Relaxed);
                return;
            }
        };
        let notice = IncidentActivationNotice {
            generation: activation.generation,
            incident_id: activation.incident_id,
            until_ticks: activation.until_ticks,
        };
        for sink in sinks {
            if !sink(notice) {
                self.inner
                    .activation_notifications_dropped
                    .fetch_add(1, Ordering::Relaxed);
            }
        }
    }

    fn incident_window_ticks(&self) -> u64 {
        self.clock_frequency()
            .saturating_mul(super::INCIDENT_WINDOW.as_secs())
    }
}

impl DiagnosticProvider for IncidentCoordinator {
    fn name(&self) -> &'static str {
        "incident"
    }

    fn start(&self, session: ProviderSession, deadline: Instant) -> Result<(), ProviderError> {
        self.start_worker(session, deadline)
    }

    fn stop(&self, deadline: Instant) -> Result<(), ProviderError> {
        self.stop_worker(deadline)
    }

    fn shutdown(&self, deadline: Instant) -> Result<(), ProviderError> {
        {
            let lifecycle = lock_unpoisoned(&self.inner.lifecycle);
            if lifecycle.shutdown {
                return Ok(());
            }
        }
        self.stop_worker(deadline)?;
        let mut lifecycle = lock_unpoisoned(&self.inner.lifecycle);
        lifecycle.shutdown = true;
        self.inner.worker_state.store(
            worker_state_raw(IncidentWorkerState::Shutdown),
            Ordering::Release,
        );
        Ok(())
    }
}

pub(crate) struct IncidentActivationRegistration {
    coordinator: Weak<Inner>,
    registration_id: u64,
}

impl Drop for IncidentActivationRegistration {
    fn drop(&mut self) {
        let Some(coordinator) = self.coordinator.upgrade() else {
            return;
        };
        let mut sinks = lock_unpoisoned(&coordinator.activation_sinks);
        if let Some(index) = sinks
            .iter()
            .position(|sink| sink.registration_id == self.registration_id)
        {
            sinks.swap_remove(index);
        }
    }
}

impl fmt::Debug for IncidentCoordinator {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("IncidentCoordinator")
            .field("status", &self.status())
            .finish_non_exhaustive()
    }
}

fn receive_before<T>(receiver: &Receiver<T>, deadline: Instant) -> Result<T, String> {
    let remaining = deadline
        .checked_duration_since(Instant::now())
        .ok_or_else(|| "YDDR incident worker lifecycle deadline expired".to_string())?;
    match receiver.recv_timeout(remaining) {
        Ok(value) => Ok(value),
        Err(RecvTimeoutError::Timeout) => {
            Err("YDDR incident worker did not stop before the lifecycle deadline".to_string())
        }
        Err(RecvTimeoutError::Disconnected) => {
            Err("YDDR incident worker completion channel disconnected".to_string())
        }
    }
}

fn next_nonzero(counter: &AtomicU64) -> u64 {
    loop {
        let id = counter.fetch_add(1, Ordering::Relaxed);
        if id != 0 {
            return id;
        }
    }
}

fn describe_panic(panic: Box<dyn std::any::Any + Send>) -> String {
    if let Some(message) = panic.downcast_ref::<&str>() {
        return format!("YDDR incident worker panicked: {message}");
    }
    if let Some(message) = panic.downcast_ref::<String>() {
        return format!("YDDR incident worker panicked: {message}");
    }
    "YDDR incident worker panicked with a non-string payload".to_string()
}

fn worker_state_raw(state: IncidentWorkerState) -> u8 {
    match state {
        IncidentWorkerState::Stopped => 0,
        IncidentWorkerState::Starting => 1,
        IncidentWorkerState::Running => 2,
        IncidentWorkerState::Stopping => 3,
        IncidentWorkerState::Failed => 4,
        IncidentWorkerState::Shutdown => 5,
    }
}

fn worker_state_from_raw(state: u8) -> IncidentWorkerState {
    match state {
        1 => IncidentWorkerState::Starting,
        2 => IncidentWorkerState::Running,
        3 => IncidentWorkerState::Stopping,
        4 => IncidentWorkerState::Failed,
        5 => IncidentWorkerState::Shutdown,
        _ => IncidentWorkerState::Stopped,
    }
}

fn lock_unpoisoned<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}
