use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use crossbeam_channel::Receiver;
use crossbeam_channel::Sender;
use crossbeam_channel::TrySendError;

use super::RecorderConfig;
use super::metrics::RecorderMetrics;
use crate::DictionaryRecord;
use crate::EVENT_SCHEMA_MAJOR;
use crate::EVENT_SCHEMA_MINOR;
use crate::EventRecord;
use crate::runtime::metadata::current_monotonic_ticks;
use crate::runtime::metadata::current_thread_id;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EventPriority {
    Normal,
    Critical,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RecordOutcome {
    Queued { sequence: Option<u64> },
    Disabled,
    StaleGeneration,
    QueueFull,
    CapacityReached,
    CollectorFailed,
    InvalidEventSchema,
}

pub(crate) enum QueuedRecord {
    Event {
        generation: u64,
        event: EventRecord,
    },
    Dictionary {
        generation: u64,
        record: DictionaryRecord,
    },
}

pub(crate) struct RecorderReceivers {
    pub(crate) critical: Receiver<QueuedRecord>,
    pub(crate) normal: Receiver<QueuedRecord>,
}

pub(crate) struct SessionRecorder {
    generation: u64,
    critical: Sender<QueuedRecord>,
    normal: Sender<QueuedRecord>,
    accepting: AtomicBool,
    event_capacity_reached: AtomicBool,
    collector_failed: AtomicBool,
    next_sequence: AtomicU64,
    metrics: RecorderMetrics,
}

pub(crate) fn create_recorder(
    generation: u64,
    config: &RecorderConfig,
) -> (Arc<SessionRecorder>, RecorderReceivers) {
    let (critical_tx, critical_rx) = crossbeam_channel::bounded(config.critical_capacity());
    let (normal_tx, normal_rx) = crossbeam_channel::bounded(config.normal_capacity());
    (
        Arc::new(SessionRecorder {
            generation,
            critical: critical_tx,
            normal: normal_tx,
            accepting: AtomicBool::new(true),
            event_capacity_reached: AtomicBool::new(false),
            collector_failed: AtomicBool::new(false),
            next_sequence: AtomicU64::new(1),
            metrics: RecorderMetrics::default(),
        }),
        RecorderReceivers {
            critical: critical_rx,
            normal: normal_rx,
        },
    )
}

impl SessionRecorder {
    pub(crate) fn record_event(
        &self,
        priority: EventPriority,
        event: EventRecord,
    ) -> RecordOutcome {
        self.record_event_inner(priority, None, event)
    }

    pub(crate) fn record_event_for_generation(
        &self,
        generation: u64,
        priority: EventPriority,
        event: EventRecord,
    ) -> RecordOutcome {
        self.record_event_inner(priority, Some(generation), event)
    }

    fn record_event_inner(
        &self,
        priority: EventPriority,
        explicit_generation: Option<u64>,
        mut event: EventRecord,
    ) -> RecordOutcome {
        if event.header.schema_major != EVENT_SCHEMA_MAJOR
            || event.header.schema_minor > EVENT_SCHEMA_MINOR
        {
            self.metrics.dropped_invalid_schema();
            return RecordOutcome::InvalidEventSchema;
        }
        let event_generation = explicit_generation.unwrap_or(event.header.session_generation);
        let stale = match explicit_generation {
            Some(_) => event_generation == 0 || event_generation != self.generation,
            None => event_generation != 0 && event_generation != self.generation,
        };
        if stale {
            self.metrics.dropped_stale_generation();
            return RecordOutcome::StaleGeneration;
        }
        if let Some(outcome) = self.preflight_common() {
            return outcome;
        }
        if self.event_capacity_reached.load(Ordering::Acquire) {
            self.metrics.dropped_capacity(1);
            return RecordOutcome::CapacityReached;
        }

        let sequence = self.reserve_sequence();
        event.header.sequence = sequence;
        event.header.session_generation = self.generation;
        if event.header.monotonic_ticks == 0 {
            event.header.monotonic_ticks = current_monotonic_ticks();
        }
        if event.header.thread_id == 0 {
            event.header.thread_id = current_thread_id();
        }
        let queued = QueuedRecord::Event {
            generation: self.generation,
            event,
        };
        self.try_send(priority, queued, Some(sequence))
    }

    pub(crate) fn record_dictionary(
        &self,
        priority: EventPriority,
        record: DictionaryRecord,
    ) -> RecordOutcome {
        if let Some(outcome) = self.preflight_common() {
            return outcome;
        }
        let queued = QueuedRecord::Dictionary {
            generation: self.generation,
            record,
        };
        self.try_send(priority, queued, None)
    }

    pub(crate) fn generation(&self) -> u64 {
        self.generation
    }

    pub(crate) fn reserve_sequence(&self) -> u64 {
        self.next_sequence.fetch_add(1, Ordering::Relaxed)
    }

    pub(crate) fn close(&self) {
        self.accepting.store(false, Ordering::Release);
    }

    pub(crate) fn mark_event_capacity_reached(&self) {
        self.event_capacity_reached.store(true, Ordering::Release);
    }

    pub(crate) fn mark_collector_failed(&self) {
        self.collector_failed.store(true, Ordering::Release);
        self.accepting.store(false, Ordering::Release);
    }

    pub(crate) fn drop_queued_for_capacity(&self, count: usize) {
        self.metrics.dropped_capacity(count as u64);
    }

    pub(crate) fn drop_dictionary_for_capacity(&self) {
        self.metrics.dictionary_dropped_capacity();
    }

    pub(crate) fn metrics(&self) -> super::RecorderMetricsSnapshot {
        self.metrics.snapshot()
    }

    fn preflight_common(&self) -> Option<RecordOutcome> {
        if self.collector_failed.load(Ordering::Acquire) {
            self.metrics.dropped_collector_failed();
            return Some(RecordOutcome::CollectorFailed);
        }
        if !self.accepting.load(Ordering::Acquire) {
            self.metrics.dropped_closed();
            return Some(RecordOutcome::Disabled);
        }
        None
    }

    fn try_send(
        &self,
        priority: EventPriority,
        record: QueuedRecord,
        sequence: Option<u64>,
    ) -> RecordOutcome {
        let (sender, critical) = match priority {
            EventPriority::Normal => (&self.normal, false),
            EventPriority::Critical => (&self.critical, true),
        };
        match sender.try_send(record) {
            Ok(()) => {
                self.metrics.enqueued(critical, sender.len().max(1));
                RecordOutcome::Queued { sequence }
            }
            Err(TrySendError::Full(_)) => {
                self.metrics.dropped_full(critical);
                RecordOutcome::QueueFull
            }
            Err(TrySendError::Disconnected(_)) => {
                self.mark_collector_failed();
                self.metrics.dropped_collector_failed();
                RecordOutcome::CollectorFailed
            }
        }
    }
}
