use super::Cache;
use super::heavy_io_gate::{HeavyIoBudgetClass, HeavyIoGate};
use super::state::CacheRuntimeState;
use crate::resident::{LoadState, QueueRef};
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoKind, HeavyIoRecorder, HeavyIoStage, HookPoint, TestHooks};
use crate::touched::TouchedBlock;
use crate::{AtIo, CacheError};
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn copy_ready_block(
        state: &CacheRuntimeState,
        touched: &TouchedBlock,
        buffer: &mut [u8],
    ) -> Result<(), CacheError> {
        let entry =
            state
                .resident
                .get(touched.block_index)
                .ok_or(CacheError::InvariantViolation(
                    "resident block missing during read copy",
                ))?;
        if entry.state.load_state != LoadState::Ready {
            return Err(CacheError::InvariantViolation(
                "resident read copy requires ready block",
            ));
        }

        touched.copy_from_block(&entry.data, buffer)
    }

    pub(super) fn patch_slice<'a>(
        touched: &TouchedBlock,
        data: &'a [u8],
    ) -> Result<&'a [u8], CacheError> {
        let range = touched.buffer_range();
        if data.len() < range.end {
            return Err(CacheError::BufferTooSmall {
                context: "request write buffer",
                expected: range.end,
                actual: data.len(),
            });
        }

        Ok(&data[range])
    }

    pub(super) fn record_resident_hit_locked(
        state: &mut CacheRuntimeState,
        block_index: u64,
    ) -> Result<(), CacheError> {
        let queue_ref = match state.resident.get(block_index) {
            Some(entry) => entry.state.queue_ref,
            None => return Ok(()),
        };
        if matches!(queue_ref, QueueRef::Fifo(_)) {
            if let Some(victim_block_index) = state.resident.select_promotion_victim() {
                let blocked = state.resident.get(victim_block_index).is_none_or(|entry| {
                    entry.state.load_state != LoadState::Ready
                        || !entry.state.dirty_ranges.is_empty()
                        || !entry.state.pending_patches.is_empty()
                });
                if blocked {
                    return Ok(());
                }
            }
        }

        let _ = state.resident.record_hit(block_index)?;
        Ok(())
    }

    pub(super) fn execute_right_read(
        gate: &HeavyIoGate,
        right: &R,
        offset: u64,
        buffer: &mut [u8],
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
    ) -> Result<(), CacheError> {
        gate.run(
            HeavyIoBudgetClass::Right,
            #[cfg(any(test, feature = "test-hooks"))]
            stage,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            || {
                #[cfg(any(test, feature = "test-hooks"))]
                let started_at = Instant::now();
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::BeforeRightRead);
                let result = right.read_at(offset, buffer);
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::AfterRightRead);
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io.record(
                    stage,
                    HeavyIoKind::RightRead,
                    buffer.len(),
                    started_at.elapsed(),
                );
                result
            },
        )
    }

    pub(super) fn execute_right_write(
        gate: &HeavyIoGate,
        right: &R,
        offset: u64,
        data: &[u8],
        #[cfg(any(test, feature = "test-hooks"))] hooks: &TestHooks,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
    ) -> Result<(), CacheError> {
        gate.run(
            HeavyIoBudgetClass::Right,
            #[cfg(any(test, feature = "test-hooks"))]
            stage,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            || {
                #[cfg(any(test, feature = "test-hooks"))]
                let started_at = Instant::now();
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::BeforeRightWrite);
                let result = right.write_at(offset, data);
                #[cfg(any(test, feature = "test-hooks"))]
                hooks.reach_gate(HookPoint::AfterRightWrite);
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io.record(
                    stage,
                    HeavyIoKind::RightWrite,
                    data.len(),
                    started_at.elapsed(),
                );
                result
            },
        )
    }
}
