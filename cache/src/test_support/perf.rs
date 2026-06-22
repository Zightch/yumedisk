use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use crate::{AtIo, Cache, CacheError};

use super::{IoLogEntry, IoOperation, TestAtIo};
use crate::cache::heavy_io_gate::HeavyIoBudgetClass;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum TempIoOperation {
    Read,
    Write,
    Delete,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum HeavyIoStage {
    Foreground,
    Worker,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum HeavyIoKind {
    TempRead,
    TempWrite,
    TempDelete,
    RightRead,
    RightWrite,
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

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HeavyIoBreakdown {
    pub temp_read_ops: usize,
    pub temp_write_ops: usize,
    pub temp_delete_ops: usize,
    pub right_read_ops: usize,
    pub right_write_ops: usize,
    pub temp_read_bytes: usize,
    pub temp_write_bytes: usize,
    pub right_read_bytes: usize,
    pub right_write_bytes: usize,
    pub temp_read_time: Duration,
    pub temp_write_time: Duration,
    pub temp_delete_time: Duration,
    pub right_read_time: Duration,
    pub right_write_time: Duration,
    pub total_time: Duration,
}

impl HeavyIoBreakdown {
    fn record(&mut self, kind: HeavyIoKind, length: usize, duration: Duration) {
        self.total_time += duration;
        match kind {
            HeavyIoKind::TempRead => {
                self.temp_read_ops += 1;
                self.temp_read_bytes += length;
                self.temp_read_time += duration;
            }
            HeavyIoKind::TempWrite => {
                self.temp_write_ops += 1;
                self.temp_write_bytes += length;
                self.temp_write_time += duration;
            }
            HeavyIoKind::TempDelete => {
                self.temp_delete_ops += 1;
                self.temp_delete_time += duration;
            }
            HeavyIoKind::RightRead => {
                self.right_read_ops += 1;
                self.right_read_bytes += length;
                self.right_read_time += duration;
            }
            HeavyIoKind::RightWrite => {
                self.right_write_ops += 1;
                self.right_write_bytes += length;
                self.right_write_time += duration;
            }
        }
    }

    fn delta_since(&self, earlier: &Self) -> Self {
        Self {
            temp_read_ops: self.temp_read_ops.saturating_sub(earlier.temp_read_ops),
            temp_write_ops: self.temp_write_ops.saturating_sub(earlier.temp_write_ops),
            temp_delete_ops: self.temp_delete_ops.saturating_sub(earlier.temp_delete_ops),
            right_read_ops: self.right_read_ops.saturating_sub(earlier.right_read_ops),
            right_write_ops: self.right_write_ops.saturating_sub(earlier.right_write_ops),
            temp_read_bytes: self.temp_read_bytes.saturating_sub(earlier.temp_read_bytes),
            temp_write_bytes: self
                .temp_write_bytes
                .saturating_sub(earlier.temp_write_bytes),
            right_read_bytes: self
                .right_read_bytes
                .saturating_sub(earlier.right_read_bytes),
            right_write_bytes: self
                .right_write_bytes
                .saturating_sub(earlier.right_write_bytes),
            temp_read_time: self.temp_read_time.saturating_sub(earlier.temp_read_time),
            temp_write_time: self.temp_write_time.saturating_sub(earlier.temp_write_time),
            temp_delete_time: self
                .temp_delete_time
                .saturating_sub(earlier.temp_delete_time),
            right_read_time: self.right_read_time.saturating_sub(earlier.right_read_time),
            right_write_time: self
                .right_write_time
                .saturating_sub(earlier.right_write_time),
            total_time: self.total_time.saturating_sub(earlier.total_time),
        }
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HeavyIoStatsSnapshot {
    pub foreground: HeavyIoBreakdown,
    pub worker: HeavyIoBreakdown,
    pub gate: HeavyIoGateStatsSnapshot,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HeavyIoGateStatsSnapshot {
    pub peak_global_in_flight: usize,
    pub peak_temp_local_in_flight: usize,
    pub peak_right_in_flight: usize,
    pub foreground_wait: HeavyIoGateWaitBreakdown,
    pub worker_wait: HeavyIoGateWaitBreakdown,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HeavyIoGateWaitBreakdown {
    pub global_count: usize,
    pub temp_local_count: usize,
    pub right_count: usize,
    pub global_time: Duration,
    pub temp_local_time: Duration,
    pub right_time: Duration,
}

impl HeavyIoStatsSnapshot {
    pub fn delta_since(&self, earlier: &Self) -> Self {
        Self {
            foreground: self.foreground.delta_since(&earlier.foreground),
            worker: self.worker.delta_since(&earlier.worker),
            gate: self.gate.delta_since(&earlier.gate),
        }
    }
}

impl HeavyIoGateStatsSnapshot {
    fn delta_since(&self, earlier: &Self) -> Self {
        Self {
            peak_global_in_flight: self
                .peak_global_in_flight
                .saturating_sub(earlier.peak_global_in_flight),
            peak_temp_local_in_flight: self
                .peak_temp_local_in_flight
                .saturating_sub(earlier.peak_temp_local_in_flight),
            peak_right_in_flight: self
                .peak_right_in_flight
                .saturating_sub(earlier.peak_right_in_flight),
            foreground_wait: self.foreground_wait.delta_since(&earlier.foreground_wait),
            worker_wait: self.worker_wait.delta_since(&earlier.worker_wait),
        }
    }
}

impl HeavyIoGateWaitBreakdown {
    fn delta_since(&self, earlier: &Self) -> Self {
        Self {
            global_count: self.global_count.saturating_sub(earlier.global_count),
            temp_local_count: self
                .temp_local_count
                .saturating_sub(earlier.temp_local_count),
            right_count: self.right_count.saturating_sub(earlier.right_count),
            global_time: self.global_time.saturating_sub(earlier.global_time),
            temp_local_time: self.temp_local_time.saturating_sub(earlier.temp_local_time),
            right_time: self.right_time.saturating_sub(earlier.right_time),
        }
    }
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
    BlockLocal,
    ResidentAdmission,
    TempSlot,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct WaitStatsSnapshot {
    pub block_local_count: usize,
    pub resident_admission_count: usize,
    pub temp_slot_count: usize,
    pub block_local_time: Duration,
    pub resident_admission_time: Duration,
    pub temp_slot_time: Duration,
}

impl WaitStatsSnapshot {
    pub fn delta_since(&self, earlier: &Self) -> Self {
        Self {
            block_local_count: self
                .block_local_count
                .saturating_sub(earlier.block_local_count),
            resident_admission_count: self
                .resident_admission_count
                .saturating_sub(earlier.resident_admission_count),
            temp_slot_count: self.temp_slot_count.saturating_sub(earlier.temp_slot_count),
            block_local_time: self
                .block_local_time
                .saturating_sub(earlier.block_local_time),
            resident_admission_time: self
                .resident_admission_time
                .saturating_sub(earlier.resident_admission_time),
            temp_slot_time: self.temp_slot_time.saturating_sub(earlier.temp_slot_time),
        }
    }
}

#[derive(Debug, Clone)]
pub(crate) struct TempIoRecorder {
    inner: Arc<Mutex<TempIoState>>,
}

#[derive(Debug, Clone)]
pub(crate) struct HeavyIoRecorder {
    inner: Arc<Mutex<HeavyIoStatsSnapshot>>,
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

impl Default for HeavyIoRecorder {
    fn default() -> Self {
        Self {
            inner: Arc::new(Mutex::new(HeavyIoStatsSnapshot::default())),
        }
    }
}

impl HeavyIoRecorder {
    pub(crate) fn record(
        &self,
        stage: HeavyIoStage,
        kind: HeavyIoKind,
        length: usize,
        duration: Duration,
    ) {
        let mut snapshot = self.inner.lock().unwrap();
        match stage {
            HeavyIoStage::Foreground => snapshot.foreground.record(kind, length, duration),
            HeavyIoStage::Worker => snapshot.worker.record(kind, length, duration),
        }
    }

    pub(crate) fn record_gate_in_flight(&self, global: usize, temp_local: usize, right: usize) {
        let mut snapshot = self.inner.lock().unwrap();
        snapshot.gate.peak_global_in_flight = snapshot.gate.peak_global_in_flight.max(global);
        snapshot.gate.peak_temp_local_in_flight =
            snapshot.gate.peak_temp_local_in_flight.max(temp_local);
        snapshot.gate.peak_right_in_flight = snapshot.gate.peak_right_in_flight.max(right);
    }

    pub(crate) fn record_gate_global_wait(&self, stage: HeavyIoStage, duration: Duration) {
        let mut snapshot = self.inner.lock().unwrap();
        let breakdown = match stage {
            HeavyIoStage::Foreground => &mut snapshot.gate.foreground_wait,
            HeavyIoStage::Worker => &mut snapshot.gate.worker_wait,
        };
        breakdown.global_count += 1;
        breakdown.global_time += duration;
    }

    pub(crate) fn record_gate_class_wait(
        &self,
        stage: HeavyIoStage,
        class: HeavyIoBudgetClass,
        duration: Duration,
    ) {
        let mut snapshot = self.inner.lock().unwrap();
        let breakdown = match stage {
            HeavyIoStage::Foreground => &mut snapshot.gate.foreground_wait,
            HeavyIoStage::Worker => &mut snapshot.gate.worker_wait,
        };
        match class {
            HeavyIoBudgetClass::TempLocal => {
                breakdown.temp_local_count += 1;
                breakdown.temp_local_time += duration;
            }
            HeavyIoBudgetClass::Right => {
                breakdown.right_count += 1;
                breakdown.right_time += duration;
            }
        }
    }

    pub(crate) fn snapshot(&self) -> HeavyIoStatsSnapshot {
        self.inner.lock().unwrap().clone()
    }

    pub(crate) fn reset(&self) {
        *self.inner.lock().unwrap() = HeavyIoStatsSnapshot::default();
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
            WaitKind::BlockLocal => {
                snapshot.block_local_count += 1;
                snapshot.block_local_time += duration;
            }
            WaitKind::ResidentAdmission => {
                snapshot.resident_admission_count += 1;
                snapshot.resident_admission_time += duration;
            }
            WaitKind::TempSlot => {
                snapshot.temp_slot_count += 1;
                snapshot.temp_slot_time += duration;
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
    pub peak_temp_flush_in_flight: usize,
    pub peak_temp_snapshot_write_in_flight: usize,
    pub peak_temp_live: usize,
    pub temp_snapshot_write_completions: usize,
    pub temp_flush_completions: usize,
    pub heavy_io_gate: HeavyIoGateStatsSnapshot,
    pub foreground_heavy_io: HeavyIoBreakdown,
    pub worker_heavy_io: HeavyIoBreakdown,
    pub wait_block_local_count: usize,
    pub wait_resident_admission_count: usize,
    pub wait_temp_slot_count: usize,
    pub wait_block_local_time: Duration,
    pub wait_resident_admission_time: Duration,
    pub wait_temp_slot_time: Duration,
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
    heavy_io_start: HeavyIoStatsSnapshot,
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
        cache.reset_heavy_io_stats();
        Self {
            started_at: Instant::now(),
            wait_start: cache.wait_stats_snapshot(),
            heavy_io_start: cache.heavy_io_stats_snapshot(),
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
        let heavy_io_delta = cache
            .heavy_io_stats_snapshot()
            .delta_since(&self.heavy_io_start);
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
            peak_temp_flush_in_flight: temp_concurrency.peak_flush_in_flight,
            peak_temp_snapshot_write_in_flight: temp_concurrency.peak_snapshot_write_in_flight,
            peak_temp_live: temp_concurrency.peak_live,
            temp_snapshot_write_completions: temp_concurrency.snapshot_write_completions,
            temp_flush_completions: temp_concurrency.flush_completions,
            heavy_io_gate: heavy_io_delta.gate,
            foreground_heavy_io: heavy_io_delta.foreground,
            worker_heavy_io: heavy_io_delta.worker,
            wait_block_local_count: wait_delta.block_local_count,
            wait_resident_admission_count: wait_delta.resident_admission_count,
            wait_temp_slot_count: wait_delta.temp_slot_count,
            wait_block_local_time: wait_delta.block_local_time,
            wait_resident_admission_time: wait_delta.resident_admission_time,
            wait_temp_slot_time: wait_delta.temp_slot_time,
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
