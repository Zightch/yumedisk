mod collector;
mod config;
mod metrics;
mod queue;

pub use config::RecorderConfig;
pub use metrics::RecorderMetricsSnapshot;
pub use metrics::RecorderRuntimeSnapshot;
pub use queue::EventPriority;
pub use queue::RecordOutcome;

pub(crate) use collector::CollectorFinalization;
pub(crate) use collector::CollectorHandle;
pub(crate) use collector::CollectorStopError;
pub(crate) use collector::spawn_collector;
pub(crate) use queue::RecorderReceivers;
pub(crate) use queue::SessionRecorder;
pub(crate) use queue::create_recorder;

#[cfg(test)]
mod tests;
