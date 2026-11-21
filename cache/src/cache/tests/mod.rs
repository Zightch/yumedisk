mod basics;
mod concurrency;
mod diagnostics;
mod eviction;
mod io_paths;
mod perf;
mod pressure;
mod resident;
mod worker;

pub(super) use std::sync::{Arc, Mutex, mpsc};
pub(super) use std::thread;
pub(super) use std::time::Duration;

pub(super) use super::Cache;
pub(super) use super::state::{
    ActiveTempOp, ResidentTemp, SpilledDirty, TempLifecycle, TempOpKind,
};
pub(super) use crate::resident::LoadState;
pub(super) use crate::test_support::{
    HookPoint, IoFailureController, IoOperation, IoTimings, ManualGateController, MemoryAtIo,
    QueueKindSnapshot, TempFailureController, TempFaultOperation, TestHooks, TestTempDir,
    wait_until,
};
pub(super) use crate::{AtIo, CacheConfig, CacheError, TempBackendKind};

#[derive(Debug, Clone, PartialEq, Eq)]
enum IoCall {
    Read { offset: u64, length: usize },
    Write { offset: u64, length: usize },
}

#[derive(Debug)]
struct MockAtIoInner {
    calls: Mutex<Vec<IoCall>>,
    storage: Mutex<Vec<u8>>,
    read_delay: Duration,
    write_delay: Duration,
    write_failures_remaining: Mutex<usize>,
}

#[derive(Debug, Clone)]
struct MockAtIo {
    inner: Arc<MockAtIoInner>,
}

impl MockAtIo {
    fn new(
        storage: Vec<u8>,
        read_delay: Duration,
        write_delay: Duration,
        write_failures: usize,
    ) -> Self {
        Self {
            inner: Arc::new(MockAtIoInner {
                calls: Mutex::new(Vec::new()),
                storage: Mutex::new(storage),
                read_delay,
                write_delay,
                write_failures_remaining: Mutex::new(write_failures),
            }),
        }
    }

    fn with_len(length: usize) -> Self {
        Self::new(test_bytes(length), Duration::ZERO, Duration::ZERO, 0)
    }

    fn with_delay(length: usize, read_delay: Duration) -> Self {
        Self::new(test_bytes(length), read_delay, Duration::ZERO, 0)
    }

    fn with_write_delay(length: usize, write_delay: Duration) -> Self {
        Self::new(test_bytes(length), Duration::ZERO, write_delay, 0)
    }

    fn take_calls(&self) -> Vec<IoCall> {
        self.inner.calls.lock().unwrap().drain(..).collect()
    }

    fn calls_snapshot(&self) -> Vec<IoCall> {
        self.inner.calls.lock().unwrap().clone()
    }

    fn storage_slice(&self, offset: usize, length: usize) -> Vec<u8> {
        self.inner.storage.lock().unwrap()[offset..offset + length].to_vec()
    }
}

impl AtIo for MockAtIo {
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        self.inner.calls.lock().unwrap().push(IoCall::Read {
            offset,
            length: buffer.len(),
        });
        if self.inner.read_delay != Duration::ZERO {
            thread::sleep(self.inner.read_delay);
        }

        let start = usize::try_from(offset)
            .map_err(|_| CacheError::ArithmeticOverflow("mock read offset"))?;
        let end = start
            .checked_add(buffer.len())
            .ok_or(CacheError::ArithmeticOverflow("mock read end"))?;
        let storage = self.inner.storage.lock().unwrap();
        buffer.copy_from_slice(&storage[start..end]);
        Ok(())
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        self.inner.calls.lock().unwrap().push(IoCall::Write {
            offset,
            length: data.len(),
        });
        if self.inner.write_delay != Duration::ZERO {
            thread::sleep(self.inner.write_delay);
        }
        {
            let mut failures_remaining = self.inner.write_failures_remaining.lock().unwrap();
            if *failures_remaining > 0 {
                *failures_remaining -= 1;
                return Err(CacheError::NotImplemented);
            }
        }

        let start = usize::try_from(offset)
            .map_err(|_| CacheError::ArithmeticOverflow("mock write offset"))?;
        let end = start
            .checked_add(data.len())
            .ok_or(CacheError::ArithmeticOverflow("mock write end"))?;
        let mut storage = self.inner.storage.lock().unwrap();
        storage[start..end].copy_from_slice(data);
        Ok(())
    }
}

impl Default for MockAtIo {
    fn default() -> Self {
        Self::with_len(256)
    }
}

fn test_config(block_size_bytes: u32) -> CacheConfig {
    CacheConfig {
        fifo_capacity_blocks: 2,
        lru_capacity_blocks: 2,
        block_size_bytes,
        dirty_scan_interval: Duration::from_secs(1),
        temp_io_parallelism: 1,
        pre_write_slots: 64,
        pre_write_ttl: Duration::from_millis(200),
        temp_backend: TempBackendKind::File,
        temp_slots: 1,
        temp_dir: "tmp/cache-tests".into(),
    }
}

fn test_bytes(length: usize) -> Vec<u8> {
    (0..length).map(|index| index as u8).collect()
}

fn expected_bytes(offset: usize, length: usize) -> Vec<u8> {
    (offset..offset + length).map(|index| index as u8).collect()
}

fn patterned_bytes(length: usize, start: u8) -> Vec<u8> {
    (0..length)
        .map(|index| start.wrapping_add(index as u8))
        .collect()
}

fn open_all_hooks_except(gate: &ManualGateController, blocked: HookPoint) {
    for point in [
        HookPoint::DebugSnapshot,
        HookPoint::BeforeRightRead,
        HookPoint::AfterRightRead,
        HookPoint::BeforeRightWrite,
        HookPoint::AfterRightWrite,
        HookPoint::AfterTempRightWriteAckBeforeRetire,
        HookPoint::BeforeDirtyVictimSpillTempWrite,
        HookPoint::AfterDirtyVictimSpillTempWrite,
    ] {
        if point != blocked {
            gate.open(point);
        }
    }
}
