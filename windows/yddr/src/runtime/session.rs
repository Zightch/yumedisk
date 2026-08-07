use std::fmt;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::time::Instant;

use super::EventPriority;
use super::RecordOutcome;
use super::RecorderRuntimeSnapshot;
use super::SessionRecorder;
use super::metadata::SessionMetadata;
use crate::ClockCalibration;
use crate::DictionaryRecord;
use crate::EventRecord;
use crate::SessionId;

const SESSION_PREPARED: u8 = 0;
const SESSION_ACTIVE: u8 = 1;
const SESSION_CLOSED: u8 = 2;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiagnosticSessionInfo {
    pub session_id: SessionId,
    pub generation: u64,
    pub directory: PathBuf,
    pub started_utc_unix_ns: i64,
    pub clock: ClockCalibration,
}

impl DiagnosticSessionInfo {
    pub(crate) fn from_metadata(metadata: SessionMetadata, directory: PathBuf) -> Self {
        Self {
            session_id: metadata.session_id,
            generation: metadata.generation,
            directory,
            started_utc_unix_ns: metadata.started_utc_unix_ns,
            clock: metadata.clock,
        }
    }
}

pub(crate) struct SessionGate {
    info: DiagnosticSessionInfo,
    lifecycle: AtomicU8,
    in_flight: AtomicUsize,
    recorder: Arc<SessionRecorder>,
    drain_lock: Mutex<()>,
    drain_changed: Condvar,
}

impl SessionGate {
    pub(crate) fn new(info: DiagnosticSessionInfo, recorder: Arc<SessionRecorder>) -> Arc<Self> {
        Arc::new(Self {
            info,
            lifecycle: AtomicU8::new(SESSION_PREPARED),
            in_flight: AtomicUsize::new(0),
            recorder,
            drain_lock: Mutex::new(()),
            drain_changed: Condvar::new(),
        })
    }

    pub(crate) fn info(&self) -> &DiagnosticSessionInfo {
        &self.info
    }

    pub(crate) fn activate(&self) -> Result<(), SessionGateError> {
        self.lifecycle
            .compare_exchange(
                SESSION_PREPARED,
                SESSION_ACTIVE,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map(|_| ())
            .map_err(|_| SessionGateError::NotPrepared)
    }

    pub(crate) fn close(&self) {
        self.lifecycle.store(SESSION_CLOSED, Ordering::Release);
    }

    pub(crate) fn try_enter(self: &Arc<Self>) -> Option<DiagnosticSessionLease> {
        if self.lifecycle.load(Ordering::Acquire) != SESSION_ACTIVE {
            return None;
        }

        self.in_flight.fetch_add(1, Ordering::AcqRel);
        if self.lifecycle.load(Ordering::Acquire) == SESSION_ACTIVE {
            return Some(DiagnosticSessionLease {
                session: Arc::clone(self),
            });
        }

        self.leave();
        None
    }

    pub(crate) fn wait_for_drain(&self, deadline: Instant) -> bool {
        let mut guard = self
            .drain_lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        loop {
            if self.in_flight.load(Ordering::Acquire) == 0 {
                return true;
            }

            let now = Instant::now();
            if now >= deadline {
                return false;
            }
            let wait = deadline.saturating_duration_since(now);
            let (next_guard, timeout) = self
                .drain_changed
                .wait_timeout(guard, wait)
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            guard = next_guard;
            if timeout.timed_out() && self.in_flight.load(Ordering::Acquire) != 0 {
                return false;
            }
        }
    }

    pub(crate) fn recorder(&self) -> &Arc<SessionRecorder> {
        &self.recorder
    }

    fn leave(&self) {
        let previous = self.in_flight.fetch_sub(1, Ordering::AcqRel);
        debug_assert!(previous > 0, "YDDR session lease count underflow");
        if previous == 1 {
            let _guard = self
                .drain_lock
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            self.drain_changed.notify_all();
        }
    }
}

#[derive(Clone)]
pub struct DiagnosticSessionHandle {
    session: Arc<SessionGate>,
}

impl DiagnosticSessionHandle {
    pub(crate) fn new(session: Arc<SessionGate>) -> Self {
        Self { session }
    }

    pub fn info(&self) -> &DiagnosticSessionInfo {
        self.session.info()
    }

    pub fn try_enter(&self) -> Option<DiagnosticSessionLease> {
        self.session.try_enter()
    }

    pub fn record_event(&self, priority: EventPriority, event: EventRecord) -> RecordOutcome {
        match self.try_enter() {
            Some(lease) => lease.record_event(priority, event),
            None => RecordOutcome::Disabled,
        }
    }

    pub fn record_dictionary(
        &self,
        priority: EventPriority,
        record: DictionaryRecord,
    ) -> RecordOutcome {
        match self.try_enter() {
            Some(lease) => lease.record_dictionary(priority, record),
            None => RecordOutcome::Disabled,
        }
    }
}

impl fmt::Debug for DiagnosticSessionHandle {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("DiagnosticSessionHandle")
            .field("info", self.info())
            .finish_non_exhaustive()
    }
}

pub struct DiagnosticSessionLease {
    session: Arc<SessionGate>,
}

impl DiagnosticSessionLease {
    pub fn info(&self) -> &DiagnosticSessionInfo {
        self.session.info()
    }

    pub fn generation(&self) -> u64 {
        self.session.info.generation
    }

    pub fn record_event(&self, priority: EventPriority, event: EventRecord) -> RecordOutcome {
        self.session.recorder.record_event(priority, event)
    }

    pub(crate) fn record_event_for_generation(
        &self,
        generation: u64,
        priority: EventPriority,
        event: EventRecord,
    ) -> RecordOutcome {
        self.session
            .recorder
            .record_event_for_generation(generation, priority, event)
    }

    pub fn record_dictionary(
        &self,
        priority: EventPriority,
        record: DictionaryRecord,
    ) -> RecordOutcome {
        self.session.recorder.record_dictionary(priority, record)
    }

    pub(crate) fn record_incident_dictionary(&self, record: DictionaryRecord) -> RecordOutcome {
        self.session.recorder.record_incident_dictionary(record)
    }

    pub fn next_dictionary_id(&self) -> u64 {
        self.session.recorder.reserve_dictionary_id()
    }

    pub fn recorder_runtime(&self) -> RecorderRuntimeSnapshot {
        self.session.recorder.runtime_metrics()
    }
}

impl fmt::Debug for DiagnosticSessionLease {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("DiagnosticSessionLease")
            .field("info", self.info())
            .finish_non_exhaustive()
    }
}

impl Drop for DiagnosticSessionLease {
    fn drop(&mut self) {
        self.session.leave();
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum SessionGateError {
    NotPrepared,
}
