use super::Cache;
use super::state::CacheRuntimeState;
use crate::resident::LoadState;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoKind, HeavyIoStage, HookPoint};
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
        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.hooks().reach_gate(HookPoint::BeforeRightRead);
        let result = self.right.read_at(offset, buffer);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.hooks().reach_gate(HookPoint::AfterRightRead);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.heavy_io().record(
            HeavyIoStage::Foreground,
            HeavyIoKind::RightRead,
            buffer.len(),
            started_at.elapsed(),
        );
        result
    }

    #[allow(dead_code)]
    pub(super) fn write_right_block(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        self.layout.validate_right_io(offset, data.len())?;
        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.hooks().reach_gate(HookPoint::BeforeRightWrite);
        let result = self.right.write_at(offset, data);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.hooks().reach_gate(HookPoint::AfterRightWrite);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.heavy_io().record(
            HeavyIoStage::Foreground,
            HeavyIoKind::RightWrite,
            data.len(),
            started_at.elapsed(),
        );
        result
    }

    pub(super) fn read_temp_block_foreground(
        &self,
        block_index: u64,
        buffer: &mut [u8],
    ) -> Result<(), CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        let result = self.deps.temp().read_block(block_index, buffer);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.heavy_io().record(
            HeavyIoStage::Foreground,
            HeavyIoKind::TempRead,
            buffer.len(),
            started_at.elapsed(),
        );
        result
    }

    pub(super) fn write_temp_block_foreground(
        &self,
        block_index: u64,
        data: &[u8],
    ) -> Result<(), CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        let result = self.deps.temp().write_block(block_index, data);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.heavy_io().record(
            HeavyIoStage::Foreground,
            HeavyIoKind::TempWrite,
            data.len(),
            started_at.elapsed(),
        );
        result
    }

    #[allow(dead_code)]
    pub(super) fn remove_temp_block_foreground(&self, block_index: u64) -> Result<(), CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        let started_at = Instant::now();
        let result = self.deps.temp().remove_block(block_index);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.heavy_io().record(
            HeavyIoStage::Foreground,
            HeavyIoKind::TempDelete,
            0,
            started_at.elapsed(),
        );
        result
    }
}
