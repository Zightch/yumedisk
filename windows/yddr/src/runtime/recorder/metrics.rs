use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use crate::RecorderStatistics;

pub type RecorderMetricsSnapshot = RecorderStatistics;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RecorderRuntimeSnapshot {
    pub statistics: RecorderMetricsSnapshot,
    pub normal_depth: u64,
    pub normal_capacity: u64,
    pub critical_depth: u64,
    pub critical_capacity: u64,
    pub incident_depth: u64,
    pub incident_capacity: u64,
    pub finalization_depth: u64,
    pub collector_batch_bytes: u64,
    pub event_bytes_written: u64,
    pub dictionary_bytes_written: u64,
    pub event_file_count: u64,
    pub final_event_budget_remaining: u64,
    pub incident_event_budget_remaining: u64,
    pub event_capacity_reached: bool,
    pub incident_capacity_reached: bool,
    pub collector_failed: bool,
}

#[derive(Default)]
pub(crate) struct RecorderMetrics {
    normal_enqueued: AtomicU64,
    critical_enqueued: AtomicU64,
    incident_enqueued: AtomicU64,
    final_enqueued: AtomicU64,
    normal_dropped_full: AtomicU64,
    critical_dropped_full: AtomicU64,
    incident_dropped_full: AtomicU64,
    incident_dropped_capacity: AtomicU64,
    dropped_closed: AtomicU64,
    dropped_stale_generation: AtomicU64,
    dropped_capacity: AtomicU64,
    dropped_collector_failed: AtomicU64,
    dropped_invalid_schema: AtomicU64,
    dictionary_dropped_capacity: AtomicU64,
    normal_max_depth: AtomicU64,
    critical_max_depth: AtomicU64,
    incident_max_depth: AtomicU64,
    final_max_depth: AtomicU64,
    collector_batch_bytes: AtomicU64,
    event_bytes_written: AtomicU64,
    dictionary_bytes_written: AtomicU64,
    event_file_count: AtomicU64,
}

impl RecorderMetrics {
    pub(crate) fn enqueued(&self, critical: bool, depth: usize) {
        if critical {
            self.critical_enqueued.fetch_add(1, Ordering::Relaxed);
            update_max(&self.critical_max_depth, depth as u64);
        } else {
            self.normal_enqueued.fetch_add(1, Ordering::Relaxed);
            update_max(&self.normal_max_depth, depth as u64);
        }
    }

    pub(crate) fn final_enqueued(&self, depth: usize) {
        self.final_enqueued.fetch_add(1, Ordering::Relaxed);
        update_max(&self.final_max_depth, depth as u64);
    }

    pub(crate) fn incident_enqueued(&self, depth: usize) {
        self.incident_enqueued.fetch_add(1, Ordering::Relaxed);
        update_max(&self.incident_max_depth, depth as u64);
    }

    pub(crate) fn dropped_full(&self, critical: bool) {
        if critical {
            self.critical_dropped_full.fetch_add(1, Ordering::Relaxed);
        } else {
            self.normal_dropped_full.fetch_add(1, Ordering::Relaxed);
        }
    }

    pub(crate) fn incident_dropped_full(&self) {
        self.incident_dropped_full.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn incident_dropped_capacity(&self, count: u64) {
        self.incident_dropped_capacity
            .fetch_add(count, Ordering::Relaxed);
    }

    pub(crate) fn dropped_closed(&self) {
        self.dropped_closed.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn dropped_stale_generation(&self) {
        self.dropped_stale_generation
            .fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn dropped_capacity(&self, count: u64) {
        self.dropped_capacity.fetch_add(count, Ordering::Relaxed);
    }

    pub(crate) fn dropped_collector_failed(&self) {
        self.dropped_collector_failed
            .fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn dropped_invalid_schema(&self) {
        self.dropped_invalid_schema.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn dictionary_dropped_capacity(&self) {
        self.dictionary_dropped_capacity
            .fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn snapshot(&self) -> RecorderMetricsSnapshot {
        RecorderStatistics {
            normal_enqueued: self.normal_enqueued.load(Ordering::Relaxed),
            critical_enqueued: self.critical_enqueued.load(Ordering::Relaxed),
            incident_enqueued: self.incident_enqueued.load(Ordering::Relaxed),
            final_enqueued: self.final_enqueued.load(Ordering::Relaxed),
            normal_dropped_full: self.normal_dropped_full.load(Ordering::Relaxed),
            critical_dropped_full: self.critical_dropped_full.load(Ordering::Relaxed),
            incident_dropped_full: self.incident_dropped_full.load(Ordering::Relaxed),
            incident_dropped_capacity: self.incident_dropped_capacity.load(Ordering::Relaxed),
            dropped_closed: self.dropped_closed.load(Ordering::Relaxed),
            dropped_stale_generation: self.dropped_stale_generation.load(Ordering::Relaxed),
            dropped_capacity: self.dropped_capacity.load(Ordering::Relaxed),
            dropped_collector_failed: self.dropped_collector_failed.load(Ordering::Relaxed),
            dropped_invalid_schema: self.dropped_invalid_schema.load(Ordering::Relaxed),
            dictionary_dropped_capacity: self.dictionary_dropped_capacity.load(Ordering::Relaxed),
            normal_max_depth: self.normal_max_depth.load(Ordering::Relaxed),
            critical_max_depth: self.critical_max_depth.load(Ordering::Relaxed),
            incident_max_depth: self.incident_max_depth.load(Ordering::Relaxed),
            final_max_depth: self.final_max_depth.load(Ordering::Relaxed),
        }
    }

    pub(crate) fn update_collector(
        &self,
        batch_bytes: u64,
        event_bytes_written: u64,
        dictionary_bytes_written: u64,
        event_file_count: u64,
    ) {
        self.collector_batch_bytes
            .store(batch_bytes, Ordering::Relaxed);
        self.event_bytes_written
            .store(event_bytes_written, Ordering::Relaxed);
        self.dictionary_bytes_written
            .store(dictionary_bytes_written, Ordering::Relaxed);
        self.event_file_count
            .store(event_file_count, Ordering::Relaxed);
    }

    pub(crate) fn collector_snapshot(&self) -> (u64, u64, u64, u64) {
        (
            self.collector_batch_bytes.load(Ordering::Relaxed),
            self.event_bytes_written.load(Ordering::Relaxed),
            self.dictionary_bytes_written.load(Ordering::Relaxed),
            self.event_file_count.load(Ordering::Relaxed),
        )
    }
}

fn update_max(target: &AtomicU64, candidate: u64) {
    let mut current = target.load(Ordering::Relaxed);
    while candidate > current {
        match target.compare_exchange_weak(current, candidate, Ordering::Relaxed, Ordering::Relaxed)
        {
            Ok(_) => break,
            Err(actual) => current = actual,
        }
    }
}
