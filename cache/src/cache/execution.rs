use super::Runtime;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoKind, HeavyIoStage, HookPoint};
use crate::{ByteIo, CacheError};

impl<R: ByteIo> Runtime<R> {
    pub(super) fn execute_right_read(
        &self,
        offset: u64,
        buffer: &mut [u8],
        #[cfg(any(test, feature = "test-hooks"))] stage: HeavyIoStage,
    ) -> Result<(), CacheError> {
        self.execute_io(
            #[cfg(any(test, feature = "test-hooks"))]
            (stage, HeavyIoKind::RightRead, buffer.len()),
            || {
                self.right
                    .read_at(offset, buffer)
                    .map_err(|source| CacheError::BackendIo {
                        operation: "read_at",
                        source,
                    })
            },
        )
    }

    pub(super) fn execute_right_write(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        self.execute_io(
            #[cfg(any(test, feature = "test-hooks"))]
            (HeavyIoStage::Worker, HeavyIoKind::RightWrite, data.len()),
            || {
                self.right
                    .write_at(offset, data)
                    .map_err(|source| CacheError::BackendIo {
                        operation: "write_at",
                        source,
                    })
            },
        )
    }

    fn execute_io(
        &self,
        #[cfg(any(test, feature = "test-hooks"))] (stage, kind, len): (
            HeavyIoStage,
            HeavyIoKind,
            usize,
        ),
        operation: impl FnOnce() -> Result<(), CacheError>,
    ) -> Result<(), CacheError> {
        let _permit = self.heavy_io_gate.acquire(
            #[cfg(any(test, feature = "test-hooks"))]
            stage,
            #[cfg(any(test, feature = "test-hooks"))]
            &self.heavy_io,
        );
        #[cfg(any(test, feature = "test-hooks"))]
        let (start, after) = {
            let (before, after) = match kind {
                HeavyIoKind::RightRead => (HookPoint::BeforeRightRead, HookPoint::AfterRightRead),
                HeavyIoKind::RightWrite => {
                    (HookPoint::BeforeRightWrite, HookPoint::AfterRightWrite)
                }
            };
            let start = std::time::Instant::now();
            self.hooks.reach_gate(before);
            (start, after)
        };
        let result = operation();
        #[cfg(any(test, feature = "test-hooks"))]
        {
            self.hooks.reach_gate(after);
            self.heavy_io.record(stage, kind, len, start.elapsed());
        }
        result
    }
}
