use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::Arc;
use std::thread;
use std::thread::JoinHandle;
use std::time::Instant;

use crossbeam_channel::Receiver;
use crossbeam_channel::Sender;
use crossbeam_channel::TryRecvError;
use thiserror::Error;

use super::RecorderConfig;
use super::RecorderReceivers;
use super::SessionRecorder;
use super::queue::QueuedEventMode;
use super::queue::QueuedRecord;
use crate::EventHeader;
use crate::EventRecord;
use crate::ManifestProviderStatus;
use crate::SessionFinalization;
use crate::SessionStore;
use crate::StoreWriteMode;
use crate::StoreWriteOutcome;
use crate::runtime::IncidentActivationNotice;
use crate::runtime::metadata::current_monotonic_ticks;
use crate::schema::provider;

const CORE_EVENT_CAPACITY_REACHED: u16 = 1;
const CORE_EVENT_INCIDENT_CAPACITY_REACHED: u16 = 2;

pub(crate) struct CollectorFinalization {
    pub(crate) providers: Vec<ManifestProviderStatus>,
}

pub(crate) struct CollectorHandle {
    recorder: Arc<SessionRecorder>,
    control: Sender<CollectorControl>,
    result: Receiver<CollectorExit>,
    join: Option<JoinHandle<()>>,
    command: CollectorCommandState,
}

pub(crate) fn spawn_collector(
    store: SessionStore,
    recorder: Arc<SessionRecorder>,
    receivers: RecorderReceivers,
    config: RecorderConfig,
) -> Result<CollectorHandle, CollectorStopError> {
    let (control_tx, control_rx) = crossbeam_channel::bounded(1);
    let (result_tx, result_rx) = crossbeam_channel::bounded(1);
    let thread_recorder = Arc::clone(&recorder);
    let join = thread::Builder::new()
        .name("yumedisk-diagnostic-collector".to_string())
        .spawn(move || {
            let exit = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                run_collector(store, thread_recorder, receivers, control_rx, config)
            }))
            .unwrap_or_else(|_| CollectorExit::Failed("collector thread panicked".to_string()));
            let _ = result_tx.send(exit);
        })
        .map_err(CollectorStopError::Spawn)?;
    Ok(CollectorHandle {
        recorder,
        control: control_tx,
        result: result_rx,
        join: Some(join),
        command: CollectorCommandState::Open,
    })
}

impl CollectorHandle {
    pub(crate) fn activation_sink(
        &self,
    ) -> Arc<dyn Fn(IncidentActivationNotice) -> bool + Send + Sync> {
        let control = self.control.clone();
        Arc::new(move |notice| control.try_send(CollectorControl::Snapshot(notice)).is_ok())
    }

    pub(crate) fn finish(
        &mut self,
        finalization: CollectorFinalization,
        deadline: Instant,
    ) -> Result<PathBuf, CollectorStopError> {
        self.recorder.close();
        match self.command {
            CollectorCommandState::Open => {
                match self.send_control(CollectorControl::Finish(finalization), deadline) {
                    Ok(()) | Err(CollectorStopError::ControlDisconnected) => {}
                    Err(error) => return Err(error),
                }
                self.command = CollectorCommandState::FinishSent;
            }
            CollectorCommandState::FinishSent => {}
            CollectorCommandState::AbortSent | CollectorCommandState::Done => {
                return Err(CollectorStopError::InvalidTransition);
            }
        }
        match self.wait_for_exit(deadline)? {
            CollectorExit::Finished(directory) => Ok(directory),
            CollectorExit::Aborted => Err(CollectorStopError::UnexpectedAbort),
            CollectorExit::Failed(message) => Err(CollectorStopError::Failed(message)),
            CollectorExit::StoreFinishFailed(message) => {
                Err(CollectorStopError::StoreFinish(message))
            }
        }
    }

    pub(crate) fn abort(&mut self, deadline: Instant) -> Result<(), CollectorStopError> {
        self.recorder.close();
        match self.command {
            CollectorCommandState::Open => {
                match self.send_control(CollectorControl::Abort, deadline) {
                    Ok(()) | Err(CollectorStopError::ControlDisconnected) => {}
                    Err(error) => return Err(error),
                }
                self.command = CollectorCommandState::AbortSent;
            }
            CollectorCommandState::AbortSent => {}
            CollectorCommandState::FinishSent | CollectorCommandState::Done => {
                return Err(CollectorStopError::InvalidTransition);
            }
        }
        match self.wait_for_exit(deadline)? {
            CollectorExit::Aborted => Ok(()),
            CollectorExit::Finished(_) => Err(CollectorStopError::UnexpectedFinish),
            CollectorExit::Failed(message) => Err(CollectorStopError::Failed(message)),
            CollectorExit::StoreFinishFailed(message) => {
                Err(CollectorStopError::StoreFinish(message))
            }
        }
    }

    fn send_control(
        &self,
        control: CollectorControl,
        deadline: Instant,
    ) -> Result<(), CollectorStopError> {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(CollectorStopError::Timeout);
        }
        self.control
            .send_timeout(control, remaining)
            .map_err(|error| match error {
                crossbeam_channel::SendTimeoutError::Timeout(_) => CollectorStopError::Timeout,
                crossbeam_channel::SendTimeoutError::Disconnected(_) => {
                    CollectorStopError::ControlDisconnected
                }
            })
    }

    fn wait_for_exit(&mut self, deadline: Instant) -> Result<CollectorExit, CollectorStopError> {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(CollectorStopError::Timeout);
        }
        let exit = self
            .result
            .recv_timeout(remaining)
            .map_err(|error| match error {
                crossbeam_channel::RecvTimeoutError::Timeout => CollectorStopError::Timeout,
                crossbeam_channel::RecvTimeoutError::Disconnected => {
                    CollectorStopError::ResultDisconnected
                }
            })?;
        self.command = CollectorCommandState::Done;
        if let Some(join) = self.join.take() {
            join.join()
                .map_err(|_| CollectorStopError::Join("collector thread panicked".to_string()))?;
        }
        Ok(exit)
    }
}

impl Drop for CollectorHandle {
    fn drop(&mut self) {
        self.recorder.close();
        if self.command == CollectorCommandState::Open {
            let _ = self.control.try_send(CollectorControl::Abort);
            self.command = CollectorCommandState::AbortSent;
        }
    }
}

#[derive(Debug, Error)]
pub(crate) enum CollectorStopError {
    #[error("failed to spawn YDDR collector: {0}")]
    Spawn(std::io::Error),
    #[error("YDDR collector did not stop before the deadline")]
    Timeout,
    #[error("YDDR collector control channel disconnected")]
    ControlDisconnected,
    #[error("YDDR collector result channel disconnected")]
    ResultDisconnected,
    #[error("YDDR collector failed: {0}")]
    Failed(String),
    #[error("YDDR session store finalization failed: {0}")]
    StoreFinish(String),
    #[error("YDDR collector join failed: {0}")]
    Join(String),
    #[error("invalid YDDR collector lifecycle transition")]
    InvalidTransition,
    #[error("YDDR collector aborted while a complete finish was requested")]
    UnexpectedAbort,
    #[error("YDDR collector completed while an abort was requested")]
    UnexpectedFinish,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum CollectorCommandState {
    Open,
    FinishSent,
    AbortSent,
    Done,
}

enum CollectorControl {
    Snapshot(IncidentActivationNotice),
    Finish(CollectorFinalization),
    Abort,
}

enum CollectorExit {
    Finished(PathBuf),
    Aborted,
    Failed(String),
    StoreFinishFailed(String),
}

fn run_collector(
    store: SessionStore,
    recorder: Arc<SessionRecorder>,
    receivers: RecorderReceivers,
    control: Receiver<CollectorControl>,
    config: RecorderConfig,
) -> CollectorExit {
    let mut collector = Collector::new(store, Arc::clone(&recorder), config);
    loop {
        if let Err(error) = collector.poll_post_snapshot() {
            recorder.mark_collector_failed();
            return CollectorExit::Failed(error);
        }
        crossbeam_channel::select_biased! {
            recv(control) -> command => match command {
                Ok(CollectorControl::Snapshot(notice)) => {
                    if let Err(error) = collector.start_snapshot(notice) {
                        recorder.mark_collector_failed();
                        return CollectorExit::Failed(error);
                    }
                }
                Ok(CollectorControl::Finish(finalization)) => {
                    return collector.finish(finalization, &receivers);
                }
                Ok(CollectorControl::Abort) | Err(_) => return CollectorExit::Aborted,
            },
            recv(receivers.incident) -> record => match record {
                Ok(record) => {
                    if let Err(error) = collector.accept(record) {
                        recorder.mark_collector_failed();
                        return CollectorExit::Failed(error);
                    }
                },
                Err(_) => return CollectorExit::Failed("incident queue disconnected".to_string()),
            },
            recv(receivers.critical) -> record => match record {
                Ok(record) => {
                    if let Err(error) = collector.accept(record) {
                        recorder.mark_collector_failed();
                        return CollectorExit::Failed(error);
                    }
                },
                Err(_) => return CollectorExit::Failed("critical queue disconnected".to_string()),
            },
            recv(receivers.normal) -> record => match record {
                Ok(record) => {
                    if let Err(error) = collector.accept(record) {
                        recorder.mark_collector_failed();
                        return CollectorExit::Failed(error);
                    }
                },
                Err(_) => return CollectorExit::Failed("normal queue disconnected".to_string()),
            },
            default(collector.config.flush_interval()) => {
                if let Err(error) = collector.flush_events()
                    .and_then(|_| collector.write_pending_capacity_events())
                    .and_then(|_| collector.store.flush().map_err(|error| error.to_string())) {
                    recorder.mark_collector_failed();
                    return CollectorExit::Failed(error);
                }
            }
        }
    }
}

struct Collector {
    store: SessionStore,
    recorder: Arc<SessionRecorder>,
    config: RecorderConfig,
    event_batch: Vec<EventRecord>,
    event_batch_bytes: usize,
    dictionaries: HashMap<u64, crate::DictionaryRecord>,
    capacity_event_written: bool,
    incident_capacity_event_written: bool,
    incident_writes_closed: bool,
    pending_post_snapshot: Option<PendingPostSnapshot>,
}

struct PendingPostSnapshot {
    incident_id: u64,
    due_ticks: u64,
}

impl Collector {
    fn new(store: SessionStore, recorder: Arc<SessionRecorder>, config: RecorderConfig) -> Self {
        let collector = Self {
            store,
            recorder,
            event_batch: Vec::with_capacity(config.max_batch_events()),
            event_batch_bytes: 0,
            dictionaries: HashMap::new(),
            capacity_event_written: false,
            incident_capacity_event_written: false,
            incident_writes_closed: false,
            pending_post_snapshot: None,
            config,
        };
        collector.publish_runtime_metrics();
        collector
    }

    fn accept(&mut self, queued: QueuedRecord) -> Result<(), String> {
        match queued {
            QueuedRecord::Event {
                generation,
                event,
                mode,
            } => {
                self.validate_generation(generation)?;
                match mode {
                    QueuedEventMode::Normal => self.accept_normal_event(event),
                    QueuedEventMode::IncidentReserve => self.accept_incident_event(event),
                    QueuedEventMode::FinalReserve => self.accept_final_event(event),
                }
            }
            QueuedRecord::Dictionary { generation, record } => {
                self.validate_generation(generation)?;
                self.accept_dictionary(record)
            }
        }
    }

    fn start_snapshot(&mut self, notice: IncidentActivationNotice) -> Result<(), String> {
        if let Some(previous) = self.pending_post_snapshot.take() {
            self.flush_events()?;
            // Snapshot submission is asynchronous: the store queues a bounded job and copies on
            // its own thread, so the collector never blocks on the retained-window file set.
            self.store
                .snapshot_window(previous.incident_id, "final")
                .map_err(|error| format!("previous incident final snapshot failed: {error}"))?;
            self.store.release_incident_protection();
        }
        self.flush_events()?;
        self.store
            .snapshot_window(notice.incident_id, "pre")
            .map(|_| ())
            .map_err(|error| format!("incident pre-snapshot failed: {error}"))?;
        self.pending_post_snapshot = Some(PendingPostSnapshot {
            incident_id: notice.incident_id,
            due_ticks: notice.until_ticks,
        });
        Ok(())
    }

    fn poll_post_snapshot(&mut self) -> Result<(), String> {
        let Some(pending) = self.pending_post_snapshot.as_ref() else {
            return Ok(());
        };
        if current_monotonic_ticks() < pending.due_ticks {
            return Ok(());
        }
        let pending = self
            .pending_post_snapshot
            .take()
            .expect("pending post snapshot was checked");
        self.flush_events()?;
        self.store
            .snapshot_window(pending.incident_id, "post")
            .map_err(|error| format!("incident post-snapshot failed: {error}"))?;
        self.store.release_incident_protection();
        Ok(())
    }

    fn accept_normal_event(&mut self, event: EventRecord) -> Result<(), String> {
        let event_bytes = event.encoded_len();
        if !self.event_batch.is_empty()
            && (self.event_batch.len() >= self.config.max_batch_events()
                || self.event_batch_bytes.saturating_add(event_bytes)
                    > self.config.max_batch_bytes())
        {
            self.flush_events()?;
        }
        self.event_batch_bytes = self.event_batch_bytes.saturating_add(event_bytes);
        self.event_batch.push(event);
        self.publish_runtime_metrics();
        if self.event_batch.len() >= self.config.max_batch_events()
            || self.event_batch_bytes >= self.config.max_batch_bytes()
        {
            self.flush_events()?;
        }
        Ok(())
    }

    fn accept_final_event(&mut self, event: EventRecord) -> Result<(), String> {
        self.flush_events()?;
        let outcome = match self
            .store
            .write_events(&[event], StoreWriteMode::FinalReserve)
            .map_err(|error| error.to_string())?
        {
            StoreWriteOutcome::Written => Ok(()),
            StoreWriteOutcome::CapacityReached => {
                Err("reserved final event capacity was exhausted".to_string())
            }
        };
        self.publish_runtime_metrics();
        outcome
    }

    fn accept_incident_event(&mut self, event: EventRecord) -> Result<(), String> {
        self.flush_events()?;
        if self.incident_writes_closed {
            self.recorder.drop_incident_for_capacity(1);
            self.write_incident_capacity_event()?;
            return Ok(());
        }
        let mode = if self.pending_post_snapshot.is_some() {
            StoreWriteMode::ProtectedIncidentReserve
        } else {
            StoreWriteMode::IncidentReserve
        };
        match self
            .store
            .write_events(&[event], mode)
            .map_err(|error| error.to_string())?
        {
            StoreWriteOutcome::Written => {}
            StoreWriteOutcome::CapacityReached => {
                self.incident_writes_closed = true;
                self.recorder.mark_incident_capacity_reached();
                self.recorder.drop_incident_for_capacity(1);
                self.write_incident_capacity_event()?;
            }
        }
        self.publish_runtime_metrics();
        Ok(())
    }

    fn accept_dictionary(&mut self, record: crate::DictionaryRecord) -> Result<(), String> {
        let key = record.id();
        if let Some(existing) = self.dictionaries.get(&key) {
            if existing == &record {
                return Ok(());
            }
            return Err(format!(
                "dictionary id conflict: existing_kind={}, new_kind={}, id={}",
                existing.kind(),
                record.kind(),
                record.id()
            ));
        }
        if self.dictionaries.len() as u64 >= self.config.store_limits().dictionary_max_entries {
            self.store.mark_dictionary_capacity_reached();
            self.recorder.drop_dictionary_for_capacity();
            return Ok(());
        }
        match self
            .store
            .write_dictionary(&record)
            .map_err(|error| error.to_string())?
        {
            StoreWriteOutcome::Written => {
                self.dictionaries.insert(key, record);
            }
            StoreWriteOutcome::CapacityReached => self.recorder.drop_dictionary_for_capacity(),
        }
        self.publish_runtime_metrics();
        Ok(())
    }

    fn flush_events(&mut self) -> Result<(), String> {
        if self.event_batch.is_empty() {
            return Ok(());
        }
        if self.capacity_event_written {
            self.recorder
                .drop_queued_for_capacity(self.event_batch.len());
            self.event_batch.clear();
            self.event_batch_bytes = 0;
            self.publish_runtime_metrics();
            return Ok(());
        }

        match self
            .store
            .write_events(&self.event_batch, StoreWriteMode::Normal)
            .map_err(|error| error.to_string())?
        {
            StoreWriteOutcome::Written => {}
            StoreWriteOutcome::CapacityReached => {
                self.recorder.mark_event_capacity_reached();
                self.recorder
                    .drop_queued_for_capacity(self.event_batch.len());
                self.write_capacity_event()?;
            }
        }
        self.event_batch.clear();
        self.event_batch_bytes = 0;
        self.publish_runtime_metrics();
        Ok(())
    }

    fn publish_runtime_metrics(&self) {
        let (event_bytes, dictionary_bytes, event_files) = self.store.runtime_progress();
        self.recorder.update_collector_metrics(
            self.event_batch_bytes as u64,
            event_bytes,
            dictionary_bytes,
            event_files,
        );
    }

    fn write_capacity_event(&mut self) -> Result<(), String> {
        if self.capacity_event_written {
            return Ok(());
        }
        self.capacity_event_written = true;
        let mut header = EventHeader::new(provider::CORE, CORE_EVENT_CAPACITY_REACHED);
        header.sequence = self.recorder.reserve_sequence();
        header.session_generation = self.recorder.generation();
        header.monotonic_ticks = crate::runtime::metadata::current_monotonic_ticks();
        let event = EventRecord::new(header, b"event_capacity_reached".to_vec())
            .map_err(|error| error.to_string())?;
        match self
            .store
            .write_events(&[event], StoreWriteMode::FinalReserve)
            .map_err(|error| error.to_string())?
        {
            StoreWriteOutcome::Written => Ok(()),
            StoreWriteOutcome::CapacityReached => {
                Err("reserved event capacity could not fit the capacity marker".to_string())
            }
        }
    }

    fn write_incident_capacity_event(&mut self) -> Result<(), String> {
        if self.incident_capacity_event_written {
            return Ok(());
        }
        self.incident_capacity_event_written = true;
        self.store.mark_incident_capacity_reached();
        let mut header = EventHeader::new(provider::CORE, CORE_EVENT_INCIDENT_CAPACITY_REACHED);
        header.sequence = self.recorder.reserve_sequence();
        header.session_generation = self.recorder.generation();
        header.monotonic_ticks = crate::runtime::metadata::current_monotonic_ticks();
        let event = EventRecord::new(header, b"incident_capacity_reached".to_vec())
            .map_err(|error| error.to_string())?;
        match self
            .store
            .write_events(&[event], StoreWriteMode::FinalReserve)
            .map_err(|error| error.to_string())?
        {
            StoreWriteOutcome::Written => Ok(()),
            StoreWriteOutcome::CapacityReached => Err(
                "reserved final event capacity could not fit the incident capacity marker"
                    .to_string(),
            ),
        }
    }

    fn write_pending_capacity_events(&mut self) -> Result<(), String> {
        if self.recorder.incident_capacity_reached() {
            self.write_incident_capacity_event()?;
        }
        Ok(())
    }

    fn finish(
        mut self,
        finalization: CollectorFinalization,
        receivers: &RecorderReceivers,
    ) -> CollectorExit {
        loop {
            match receivers.incident.try_recv() {
                Ok(record) => {
                    if let Err(error) = self.accept(record) {
                        self.recorder.mark_collector_failed();
                        return CollectorExit::Failed(error);
                    }
                    continue;
                }
                Err(TryRecvError::Disconnected | TryRecvError::Empty) => {}
            }
            match receivers.critical.try_recv() {
                Ok(record) => {
                    if let Err(error) = self.accept(record) {
                        self.recorder.mark_collector_failed();
                        return CollectorExit::Failed(error);
                    }
                    continue;
                }
                Err(TryRecvError::Disconnected | TryRecvError::Empty) => {}
            }
            match receivers.normal.try_recv() {
                Ok(record) => {
                    if let Err(error) = self.accept(record) {
                        self.recorder.mark_collector_failed();
                        return CollectorExit::Failed(error);
                    }
                }
                Err(TryRecvError::Disconnected | TryRecvError::Empty) => break,
            }
        }
        if let Err(error) = self.flush_events() {
            self.recorder.mark_collector_failed();
            return CollectorExit::Failed(error);
        }
        if let Err(error) = self.write_pending_capacity_events() {
            self.recorder.mark_collector_failed();
            return CollectorExit::Failed(error);
        }
        if let Some(pending) = self.pending_post_snapshot.take() {
            if let Err(error) = self.flush_events().and_then(|_| {
                self.store
                    .snapshot_window(pending.incident_id, "final")
                    .map(|_| ())
                    .map_err(|error| format!("incident final snapshot failed: {error}"))
            }) {
                self.recorder.mark_collector_failed();
                return CollectorExit::Failed(error);
            }
            self.store.release_incident_protection();
        }
        while let Some(record) = receivers.finalization.pop() {
            if let Err(error) = self.accept(record) {
                self.recorder.mark_collector_failed();
                return CollectorExit::Failed(error);
            }
        }
        let finalization = SessionFinalization {
            providers: finalization.providers,
            recorder: self.recorder.metrics(),
        };
        match self.store.finish(finalization) {
            Ok(directory) => CollectorExit::Finished(directory),
            Err(error) => {
                self.recorder.mark_collector_failed();
                CollectorExit::StoreFinishFailed(error.to_string())
            }
        }
    }

    fn validate_generation(&self, generation: u64) -> Result<(), String> {
        if generation != self.recorder.generation() {
            return Err(format!(
                "queued record generation mismatch: record={generation}, collector={}",
                self.recorder.generation()
            ));
        }
        Ok(())
    }
}
