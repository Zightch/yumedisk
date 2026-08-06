use std::collections::VecDeque;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use crossbeam_channel::Receiver;
use crossbeam_channel::Sender;
use crossbeam_channel::TrySendError;

use super::RecorderConfig;
use super::config::CAPACITY_MARKER_RESERVE_BYTES;
use super::metrics::RecorderMetrics;
use super::metrics::RecorderRuntimeSnapshot;
use crate::DictionaryRecord;
use crate::EVENT_SCHEMA_MAJOR;
use crate::EVENT_SCHEMA_MINOR;
use crate::EventRecord;
use crate::runtime::metadata::current_monotonic_ticks;
use crate::runtime::metadata::current_thread_id;
use crate::schema::CHUNK_HEADER_BYTES;
use crate::schema::EVENT_FILE_HEADER_BYTES;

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
        mode: QueuedEventMode,
    },
    Dictionary {
        generation: u64,
        record: DictionaryRecord,
    },
}

#[derive(Default)]
pub(crate) struct FinalizationBuffer {
    records: Mutex<VecDeque<QueuedRecord>>,
}

impl FinalizationBuffer {
    pub(crate) fn push(&self, record: QueuedRecord) {
        self.records
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .push_back(record);
    }

    pub(crate) fn pop(&self) -> Option<QueuedRecord> {
        self.records
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .pop_front()
    }

    pub(crate) fn len(&self) -> usize {
        self.records
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .len()
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum QueuedEventMode {
    Normal,
    FinalReserve,
}

pub(crate) struct RecorderReceivers {
    pub(crate) critical: Receiver<QueuedRecord>,
    pub(crate) normal: Receiver<QueuedRecord>,
    pub(crate) finalization: Arc<FinalizationBuffer>,
}

pub(crate) struct SessionRecorder {
    generation: u64,
    critical: Sender<QueuedRecord>,
    normal: Sender<QueuedRecord>,
    finalization: Arc<FinalizationBuffer>,
    accepting: AtomicBool,
    event_capacity_reached: AtomicBool,
    final_event_budget_remaining: AtomicU64,
    collector_failed: AtomicBool,
    next_sequence: AtomicU64,
    next_dictionary_id: AtomicU64,
    metrics: RecorderMetrics,
}

pub(crate) fn create_recorder(
    generation: u64,
    config: &RecorderConfig,
) -> (Arc<SessionRecorder>, RecorderReceivers) {
    let (critical_tx, critical_rx) = crossbeam_channel::bounded(config.critical_capacity());
    let (normal_tx, normal_rx) = crossbeam_channel::bounded(config.normal_capacity());
    let finalization = Arc::new(FinalizationBuffer::default());
    let final_event_budget = config
        .store_limits()
        .final_event_reserve_bytes
        .saturating_sub(CAPACITY_MARKER_RESERVE_BYTES);
    (
        Arc::new(SessionRecorder {
            generation,
            critical: critical_tx,
            normal: normal_tx,
            finalization: Arc::clone(&finalization),
            accepting: AtomicBool::new(true),
            event_capacity_reached: AtomicBool::new(false),
            final_event_budget_remaining: AtomicU64::new(final_event_budget),
            collector_failed: AtomicBool::new(false),
            next_sequence: AtomicU64::new(1),
            next_dictionary_id: AtomicU64::new(1),
            metrics: RecorderMetrics::default(),
        }),
        RecorderReceivers {
            critical: critical_rx,
            normal: normal_rx,
            finalization,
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
        if let Some(outcome) = self.preflight_common(false) {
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
            mode: QueuedEventMode::Normal,
        };
        self.try_send(priority, queued, Some(sequence))
    }

    pub(crate) fn record_final_event_for_generation(
        &self,
        generation: u64,
        _priority: EventPriority,
        mut event: EventRecord,
    ) -> RecordOutcome {
        if event.header.schema_major != EVENT_SCHEMA_MAJOR
            || event.header.schema_minor > EVENT_SCHEMA_MINOR
        {
            self.metrics.dropped_invalid_schema();
            return RecordOutcome::InvalidEventSchema;
        }
        if generation == 0 || generation != self.generation {
            self.metrics.dropped_stale_generation();
            return RecordOutcome::StaleGeneration;
        }
        if let Some(outcome) = self.preflight_common(true) {
            return outcome;
        }

        let reserved_bytes = (EVENT_FILE_HEADER_BYTES as u64)
            .saturating_add(CHUNK_HEADER_BYTES as u64)
            .saturating_add(event.encoded_len() as u64);
        if !self.reserve_final_event_bytes(reserved_bytes) {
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
            mode: QueuedEventMode::FinalReserve,
        };
        self.finalization.push(queued);
        self.metrics.final_enqueued(self.finalization.len());
        RecordOutcome::Queued {
            sequence: Some(sequence),
        }
    }

    pub(crate) fn record_dictionary(
        &self,
        priority: EventPriority,
        record: DictionaryRecord,
    ) -> RecordOutcome {
        if let Some(outcome) = self.preflight_common(false) {
            return outcome;
        }
        let queued = QueuedRecord::Dictionary {
            generation: self.generation,
            record,
        };
        self.try_send(priority, queued, None)
    }

    pub(crate) fn record_final_dictionary(
        &self,
        _priority: EventPriority,
        record: DictionaryRecord,
    ) -> RecordOutcome {
        if let Some(outcome) = self.preflight_common(true) {
            return outcome;
        }
        self.finalization.push(QueuedRecord::Dictionary {
            generation: self.generation,
            record,
        });
        self.metrics.final_enqueued(self.finalization.len());
        RecordOutcome::Queued { sequence: None }
    }

    pub(crate) fn generation(&self) -> u64 {
        self.generation
    }

    pub(crate) fn reserve_sequence(&self) -> u64 {
        self.next_sequence.fetch_add(1, Ordering::Relaxed)
    }

    pub(crate) fn reserve_dictionary_id(&self) -> u64 {
        loop {
            let id = self.next_dictionary_id.fetch_add(1, Ordering::Relaxed);
            if id != 0 {
                return id;
            }
        }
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

    pub(crate) fn runtime_metrics(&self) -> RecorderRuntimeSnapshot {
        let (
            collector_batch_bytes,
            event_bytes_written,
            dictionary_bytes_written,
            event_file_count,
        ) = self.metrics.collector_snapshot();
        RecorderRuntimeSnapshot {
            statistics: self.metrics.snapshot(),
            normal_depth: self.normal.len() as u64,
            normal_capacity: self.normal.capacity().unwrap_or(0) as u64,
            critical_depth: self.critical.len() as u64,
            critical_capacity: self.critical.capacity().unwrap_or(0) as u64,
            finalization_depth: self.finalization.len() as u64,
            collector_batch_bytes,
            event_bytes_written,
            dictionary_bytes_written,
            event_file_count,
            final_event_budget_remaining: self.final_event_budget_remaining.load(Ordering::Acquire),
            event_capacity_reached: self.event_capacity_reached.load(Ordering::Acquire),
            collector_failed: self.collector_failed.load(Ordering::Acquire),
        }
    }

    pub(crate) fn update_collector_metrics(
        &self,
        batch_bytes: u64,
        event_bytes_written: u64,
        dictionary_bytes_written: u64,
        event_file_count: u64,
    ) {
        self.metrics.update_collector(
            batch_bytes,
            event_bytes_written,
            dictionary_bytes_written,
            event_file_count,
        );
    }

    fn preflight_common(&self, finalization: bool) -> Option<RecordOutcome> {
        if self.collector_failed.load(Ordering::Acquire) {
            self.metrics.dropped_collector_failed();
            return Some(RecordOutcome::CollectorFailed);
        }
        if !finalization && !self.accepting.load(Ordering::Acquire) {
            self.metrics.dropped_closed();
            return Some(RecordOutcome::Disabled);
        }
        None
    }

    fn reserve_final_event_bytes(&self, bytes: u64) -> bool {
        self.final_event_budget_remaining
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |remaining| {
                remaining.checked_sub(bytes)
            })
            .is_ok()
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
