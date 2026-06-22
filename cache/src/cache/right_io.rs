use super::Cache;
use super::heavy_io_gate::{HeavyIoBudgetClass, HeavyIoGate};
use super::state::CacheRuntimeState;
use crate::resident::LoadState;
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoKind, HeavyIoRecorder, HeavyIoStage, HookPoint, TestHooks};
use crate::touched::TouchedBlock;
use crate::{AtIo, CacheError};
#[cfg(any(test, feature = "test-hooks"))]
use std::time::Instant;

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn copy_ready_block(
        &self,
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
        &self,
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

    #[allow(dead_code)]
    pub(super) fn read_right_block(
        &self,
        offset: u64,
        buffer: &mut [u8],
    ) -> Result<(), CacheError> {
        self.layout.validate_right_io(offset, buffer.len())?;
        Self::execute_right_read(
            &self.heavy_io_gate,
            self.right.as_ref(),
            offset,
            buffer,
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.hooks(),
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.heavy_io(),
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Foreground,
        )
    }

    #[allow(dead_code)]
    pub(super) fn write_right_block(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        self.layout.validate_right_io(offset, data.len())?;
        Self::execute_right_write(
            &self.heavy_io_gate,
            self.right.as_ref(),
            offset,
            data,
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.hooks(),
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.heavy_io(),
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Foreground,
        )
    }

    pub(super) fn read_temp_block_foreground(
        &self,
        block_index: u64,
        buffer: &mut [u8],
    ) -> Result<(), CacheError> {
        Self::execute_temp_read(
            &self.heavy_io_gate,
            self.deps.temp(),
            block_index,
            buffer,
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.heavy_io(),
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Foreground,
        )
    }

    #[allow(dead_code)]
    pub(super) fn remove_temp_block_foreground(&self, block_index: u64) -> Result<(), CacheError> {
        Self::execute_temp_delete(
            &self.heavy_io_gate,
            self.deps.temp(),
            block_index,
            #[cfg(any(test, feature = "test-hooks"))]
            self.deps.heavy_io(),
            #[cfg(any(test, feature = "test-hooks"))]
            HeavyIoStage::Foreground,
        )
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

    pub(super) fn execute_temp_read(
        gate: &HeavyIoGate,
        temp: &TempStore,
        block_index: u64,
        buffer: &mut [u8],
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
    ) -> Result<(), CacheError> {
        gate.run(
            HeavyIoBudgetClass::TempLocal,
            #[cfg(any(test, feature = "test-hooks"))]
            stage,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            || {
                #[cfg(any(test, feature = "test-hooks"))]
                let started_at = Instant::now();
                let result = temp.read_block(block_index, buffer);
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io.record(
                    stage,
                    HeavyIoKind::TempRead,
                    buffer.len(),
                    started_at.elapsed(),
                );
                result
            },
        )
    }

    pub(super) fn execute_temp_write(
        gate: &HeavyIoGate,
        temp: &TempStore,
        block_index: u64,
        data: &[u8],
        #[cfg(any(test, feature = "test-hooks"))] hooks: Option<(&TestHooks, HookPoint, HookPoint)>,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
    ) -> Result<(), CacheError> {
        gate.run(
            HeavyIoBudgetClass::TempLocal,
            #[cfg(any(test, feature = "test-hooks"))]
            stage,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            || {
                #[cfg(any(test, feature = "test-hooks"))]
                let started_at = Instant::now();
                #[cfg(any(test, feature = "test-hooks"))]
                if let Some((hooks, before, _)) = hooks {
                    hooks.reach_gate(before);
                }
                let result = temp.write_block(block_index, data);
                #[cfg(any(test, feature = "test-hooks"))]
                if let Some((hooks, _, after)) = hooks {
                    hooks.reach_gate(after);
                }
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io.record(
                    stage,
                    HeavyIoKind::TempWrite,
                    data.len(),
                    started_at.elapsed(),
                );
                result
            },
        )
    }

    pub(super) fn execute_temp_delete(
        gate: &HeavyIoGate,
        temp: &TempStore,
        block_index: u64,
        #[cfg(any(test, feature = "test-hooks"))] heavy_io: &HeavyIoRecorder,
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
    ) -> Result<(), CacheError> {
        gate.run(
            HeavyIoBudgetClass::TempLocal,
            #[cfg(any(test, feature = "test-hooks"))]
            stage,
            #[cfg(any(test, feature = "test-hooks"))]
            heavy_io,
            || {
                #[cfg(any(test, feature = "test-hooks"))]
                let started_at = Instant::now();
                let result = temp.remove_block(block_index);
                #[cfg(any(test, feature = "test-hooks"))]
                heavy_io.record(stage, HeavyIoKind::TempDelete, 0, started_at.elapsed());
                result
            },
        )
    }
}
