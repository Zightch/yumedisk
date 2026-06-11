use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use crate::{AtIo, Cache, CacheError};

use super::{IoLogEntry, IoOperation, TestAtIo};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum TempIoOperation {
    Read,
    Write,
    Delete,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TempIoLogEntry {
    pub sequence: u64,
    pub operation: TempIoOperation,
    pub block_index: u64,
    pub length: usize,
    pub result: Result<(), CacheError>,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct TempIoStats {
    pub read_ops: usize,
    pub write_ops: usize,
    pub delete_ops: usize,
    pub read_bytes: usize,
    pub write_bytes: usize,
}

impl TempIoStats {
    fn record(&mut self, operation: TempIoOperation, length: usize) {
        match operation {
            TempIoOperation::Read => {
                self.read_ops += 1;
                self.read_bytes += length;
            }
            TempIoOperation::Write => {
                self.write_ops += 1;
                self.write_bytes += length;
            }
            TempIoOperation::Delete => {
                self.delete_ops += 1;
            }
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum WaitKind {
    Generic,
    TempSlot,
    SpilledDirtyFlush,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct WaitStatsSnapshot {
    pub generic_count: usize,
    pub temp_slot_count: usize,
    pub spilled_dirty_flush_count: usize,
    pub generic_time: Duration,
    pub temp_slot_time: Duration,
    pub spilled_dirty_flush_time: Duration,
}

impl WaitStatsSnapshot {
    pub fn delta_since(&self, earlier: &Self) -> Self {
        Self {
            generic_count: self.generic_count.saturating_sub(earlier.generic_count),
            temp_slot_count: self.temp_slot_count.saturating_sub(earlier.temp_slot_count),
            spilled_dirty_flush_count: self
                .spilled_dirty_flush_count
                .saturating_sub(earlier.spilled_dirty_flush_count),
            generic_time: self.generic_time.saturating_sub(earlier.generic_time),
            temp_slot_time: self.temp_slot_time.saturating_sub(earlier.temp_slot_time),
            spilled_dirty_flush_time: self
                .spilled_dirty_flush_time
                .saturating_sub(earlier.spilled_dirty_flush_time),
        }
    }
}

#[derive(Debug, Clone)]
pub(crate) struct TempIoRecorder {
    inner: Arc<Mutex<TempIoState>>,
}

#[derive(Debug, Default)]
struct TempIoState {
    next_sequence: u64,
    log: Vec<TempIoLogEntry>,
    stats: TempIoStats,
}

impl Default for TempIoRecorder {
    fn default() -> Self {
        Self {
            inner: Arc::new(Mutex::new(TempIoState {
                next_sequence: 1,
                log: Vec::new(),
                stats: TempIoStats::default(),
            })),
        }
    }
}

impl TempIoRecorder {
    pub(crate) fn record(
        &self,
        operation: TempIoOperation,
        block_index: u64,
        length: usize,
        result: &Result<(), CacheError>,
    ) {
        let mut state = self.inner.lock().unwrap();
        let sequence = state.next_sequence;
        state.next_sequence += 1;
        state.stats.record(operation, length);
        state.log.push(TempIoLogEntry {
            sequence,
            operation,
            block_index,
            length,
            result: result.clone(),
        });
    }

    pub(crate) fn take_log(&self) -> Vec<TempIoLogEntry> {
        let mut log = self.inner.lock().unwrap().log.drain(..).collect::<Vec<_>>();
        log.sort_by_key(|entry| entry.sequence);
        log
    }

    pub(crate) fn stats_snapshot(&self) -> TempIoStats {
        self.inner.lock().unwrap().stats.clone()
    }
}

#[derive(Debug, Clone, Default)]
pub(crate) struct WaitRecorder {
    inner: Arc<Mutex<WaitStatsSnapshot>>,
}

impl WaitRecorder {
    pub(crate) fn record(&self, kind: WaitKind, duration: Duration) {
        let mut snapshot = self.inner.lock().unwrap();
        match kind {
            WaitKind::Generic => {
                snapshot.generic_count += 1;
                snapshot.generic_time += duration;
            }
            WaitKind::TempSlot => {
                snapshot.temp_slot_count += 1;
                snapshot.temp_slot_time += duration;
            }
            WaitKind::SpilledDirtyFlush => {
                snapshot.spilled_dirty_flush_count += 1;
                snapshot.spilled_dirty_flush_time += duration;
            }
        }
    }

    pub(crate) fn snapshot(&self) -> WaitStatsSnapshot {
        self.inner.lock().unwrap().clone()
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PerfReport {
    pub elapsed: Duration,
    pub logical_read_bytes: usize,
    pub logical_write_bytes: usize,
    pub right_read_ops: usize,
    pub right_write_ops: usize,
    pub right_read_bytes: usize,
    pub right_write_bytes: usize,
    pub temp_read_ops: usize,
    pub temp_write_ops: usize,
    pub temp_delete_ops: usize,
    pub temp_read_bytes: usize,
    pub temp_write_bytes: usize,
    pub peak_right_in_flight: usize,
    pub peak_temp_in_flight: usize,
    pub peak_temp_live: usize,
    pub temp_snapshot_write_completions: usize,
    pub temp_flush_completions: usize,
    pub wait_generic_count: usize,
    pub wait_temp_slot_count: usize,
    pub wait_spilled_dirty_flush_count: usize,
    pub wait_generic_time: Duration,
    pub wait_temp_slot_time: Duration,
    pub wait_spilled_dirty_flush_time: Duration,
}

impl PerfReport {
    pub fn effective_parallelism(&self, read_delay: Duration) -> f64 {
        if self.elapsed.is_zero() || read_delay.is_zero() || self.right_read_ops == 0 {
            return 0.0;
        }

        (self.right_read_ops as f64 * read_delay.as_secs_f64()) / self.elapsed.as_secs_f64()
    }

    pub fn backend_read_amplification(&self) -> f64 {
        if self.logical_read_bytes == 0 {
            return 0.0;
        }

        self.right_read_bytes as f64 / self.logical_read_bytes as f64
    }

    pub fn backend_write_amplification(&self) -> f64 {
        if self.logical_write_bytes == 0 {
            return 0.0;
        }

        self.right_write_bytes as f64 / self.logical_write_bytes as f64
    }
}

#[derive(Debug, Clone)]
pub struct PerfScope {
    started_at: Instant,
    wait_start: WaitStatsSnapshot,
}

impl PerfScope {
    pub fn start<R>(cache: &Cache<R>) -> Self
    where
        R: AtIo + TestAtIo + 'static,
    {
        let _ = cache.right().take_log();
        cache.right().reset_peak_in_flight_count();
        let _ = cache.take_temp_io_log();
        cache.reset_temp_concurrency();
        Self {
            started_at: Instant::now(),
            wait_start: cache.wait_stats_snapshot(),
        }
    }

    pub fn finish<R>(
        self,
        cache: &Cache<R>,
        logical_read_bytes: usize,
        logical_write_bytes: usize,
    ) -> PerfReport
    where
        R: AtIo + TestAtIo + 'static,
    {
        let elapsed = self.started_at.elapsed();
        let right_log = cache.right().take_log();
        let temp_log = cache.take_temp_io_log();
        let wait_delta = cache.wait_stats_snapshot().delta_since(&self.wait_start);
        let temp_concurrency = cache.temp_concurrency_snapshot();

        let (right_read_ops, right_write_ops, right_read_bytes, right_write_bytes) =
            aggregate_right_io(&right_log);
        let (temp_read_ops, temp_write_ops, temp_delete_ops, temp_read_bytes, temp_write_bytes) =
            aggregate_temp_io(&temp_log);

        PerfReport {
            elapsed,
            logical_read_bytes,
            logical_write_bytes,
            right_read_ops,
            right_write_ops,
            right_read_bytes,
            right_write_bytes,
            temp_read_ops,
            temp_write_ops,
            temp_delete_ops,
            temp_read_bytes,
            temp_write_bytes,
            peak_right_in_flight: cache.right().peak_in_flight_count(),
            peak_temp_in_flight: temp_concurrency.peak_in_flight,
            peak_temp_live: temp_concurrency.peak_live,
            temp_snapshot_write_completions: temp_concurrency.snapshot_write_completions,
            temp_flush_completions: temp_concurrency.flush_completions,
            wait_generic_count: wait_delta.generic_count,
            wait_temp_slot_count: wait_delta.temp_slot_count,
            wait_spilled_dirty_flush_count: wait_delta.spilled_dirty_flush_count,
            wait_generic_time: wait_delta.generic_time,
            wait_temp_slot_time: wait_delta.temp_slot_time,
            wait_spilled_dirty_flush_time: wait_delta.spilled_dirty_flush_time,
        }
    }
}

fn aggregate_right_io(log: &[IoLogEntry]) -> (usize, usize, usize, usize) {
    let mut read_ops = 0;
    let mut write_ops = 0;
    let mut read_bytes = 0;
    let mut write_bytes = 0;

    for entry in log {
        match entry.operation {
            IoOperation::Read => {
                read_ops += 1;
                read_bytes += entry.length;
            }
            IoOperation::Write => {
                write_ops += 1;
                write_bytes += entry.length;
            }
        }
    }

    (read_ops, write_ops, read_bytes, write_bytes)
}

fn aggregate_temp_io(log: &[TempIoLogEntry]) -> (usize, usize, usize, usize, usize) {
    let mut read_ops = 0;
    let mut write_ops = 0;
    let mut delete_ops = 0;
    let mut read_bytes = 0;
    let mut write_bytes = 0;

    for entry in log {
        match entry.operation {
            TempIoOperation::Read => {
                read_ops += 1;
                read_bytes += entry.length;
            }
            TempIoOperation::Write => {
                write_ops += 1;
                write_bytes += entry.length;
            }
            TempIoOperation::Delete => {
                delete_ops += 1;
            }
        }
    }

    (read_ops, write_ops, delete_ops, read_bytes, write_bytes)
}
