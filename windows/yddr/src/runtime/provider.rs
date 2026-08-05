use std::any::Any;
use std::fmt;
use std::sync::Arc;
use std::time::Instant;

use thiserror::Error;

use super::DiagnosticSessionHandle;
use super::DiagnosticSessionInfo;
use super::EventPriority;
use super::RecordOutcome;
use super::RecorderRuntimeSnapshot;
use super::SessionRecorder;
use crate::DictionaryRecord;
use crate::EventRecord;

#[derive(Clone)]
pub struct ProviderSession {
    info: DiagnosticSessionInfo,
    handle: DiagnosticSessionHandle,
    recorder: Arc<SessionRecorder>,
}

impl ProviderSession {
    pub(crate) fn new(
        info: DiagnosticSessionInfo,
        handle: DiagnosticSessionHandle,
        recorder: Arc<SessionRecorder>,
    ) -> Self {
        Self {
            info,
            handle,
            recorder,
        }
    }

    pub fn info(&self) -> &DiagnosticSessionInfo {
        &self.info
    }

    pub fn handle(&self) -> DiagnosticSessionHandle {
        self.handle.clone()
    }

    pub fn record_event(&self, priority: EventPriority, event: EventRecord) -> RecordOutcome {
        self.recorder
            .record_event_for_generation(self.info.generation, priority, event)
    }

    pub fn record_final_event(&self, priority: EventPriority, event: EventRecord) -> RecordOutcome {
        self.recorder
            .record_final_event_for_generation(self.info.generation, priority, event)
    }

    pub fn record_dictionary(
        &self,
        priority: EventPriority,
        record: DictionaryRecord,
    ) -> RecordOutcome {
        self.recorder.record_dictionary(priority, record)
    }

    pub fn next_dictionary_id(&self) -> u64 {
        self.recorder.reserve_dictionary_id()
    }

    pub fn recorder_runtime(&self) -> RecorderRuntimeSnapshot {
        self.recorder.runtime_metrics()
    }
}

impl fmt::Debug for ProviderSession {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("ProviderSession")
            .field("info", &self.info)
            .finish_non_exhaustive()
    }
}

pub trait DiagnosticProvider: Send + Sync + 'static {
    fn name(&self) -> &'static str;

    fn availability(&self) -> DiagnosticProviderAvailability {
        DiagnosticProviderAvailability::Available
    }

    fn start(&self, session: ProviderSession, deadline: Instant) -> Result<(), ProviderError>;

    fn stop(&self, deadline: Instant) -> Result<(), ProviderError>;

    fn shutdown(&self, _deadline: Instant) -> Result<(), ProviderError> {
        Ok(())
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DiagnosticProviderAvailability {
    Available,
    Unavailable,
}

#[derive(Debug, Clone, Error, PartialEq, Eq)]
#[error("{message}")]
pub struct ProviderError {
    message: Arc<str>,
}

impl ProviderError {
    pub fn new(message: impl Into<String>) -> Self {
        Self {
            message: Arc::from(message.into()),
        }
    }

    pub fn message(&self) -> &str {
        &self.message
    }
}

impl From<&str> for ProviderError {
    fn from(message: &str) -> Self {
        Self::new(message)
    }
}

impl From<String> for ProviderError {
    fn from(message: String) -> Self {
        Self::new(message)
    }
}

pub(crate) fn call_provider_start(
    provider: &dyn DiagnosticProvider,
    session: ProviderSession,
    deadline: Instant,
) -> Result<(), ProviderError> {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        provider.start(session, deadline)
    }))
    .unwrap_or_else(|panic| Err(ProviderError::new(describe_panic(panic))))
}

pub(crate) fn call_provider_availability(
    provider: &dyn DiagnosticProvider,
) -> Result<DiagnosticProviderAvailability, ProviderError> {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| provider.availability()))
        .map_err(|panic| ProviderError::new(describe_panic(panic)))
}

pub(crate) fn call_provider_stop(
    provider: &dyn DiagnosticProvider,
    deadline: Instant,
) -> Result<(), ProviderError> {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| provider.stop(deadline)))
        .unwrap_or_else(|panic| Err(ProviderError::new(describe_panic(panic))))
}

pub(crate) fn call_provider_shutdown(
    provider: &dyn DiagnosticProvider,
    deadline: Instant,
) -> Result<(), ProviderError> {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| provider.shutdown(deadline)))
        .unwrap_or_else(|panic| Err(ProviderError::new(describe_panic(panic))))
}

fn describe_panic(panic: Box<dyn Any + Send>) -> String {
    if let Some(message) = panic.downcast_ref::<&str>() {
        return format!("provider panicked: {message}");
    }
    if let Some(message) = panic.downcast_ref::<String>() {
        return format!("provider panicked: {message}");
    }
    "provider panicked with a non-string payload".to_string()
}
