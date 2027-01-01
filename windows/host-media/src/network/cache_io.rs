use std::sync::Arc;

use byteio::{ByteIo, Status, validate_range as byteio_validate_range};
use network_core::DiskSession;
use network_core::NetworkClientError;

use crate::media_bounds::align_up_capacity_bytes;
use crate::media_bounds::visible_backed_length;

use super::diagnostics::InvalidationDispatch;
use super::diagnostics::MediaDiagnostics;

pub(super) struct AlignedSession {
    session: DiskSession,
    disk_size_bytes: u64,
    logical_size_bytes: u64,
    invalidation: Arc<InvalidationDispatch>,
    diagnostics: Arc<dyn MediaDiagnostics>,
}

impl AlignedSession {
    pub(super) fn new(
        session: DiskSession,
        block_size_bytes: u32,
        invalidation: Arc<InvalidationDispatch>,
        diagnostics: Arc<dyn MediaDiagnostics>,
    ) -> Result<Self, NetworkClientError> {
        let disk_size_bytes = session.size_bytes();
        let logical_size_bytes =
            align_up_capacity_bytes(disk_size_bytes, u64::from(block_size_bytes))
                .ok_or(NetworkClientError::InvalidArgument("disk_size_bytes"))?;
        Ok(Self {
            session,
            disk_size_bytes,
            logical_size_bytes,
            invalidation,
            diagnostics,
        })
    }

    fn visible_write(&self, offset: u64, length: u64) -> Result<u64, Status> {
        byteio_validate_range(self.logical_size_bytes, offset, length)?;
        if length != 0 && self.session.metadata().read_only {
            return Err(Status::ReadOnly);
        }
        Ok(length.min(self.disk_size_bytes.saturating_sub(offset)))
    }

    fn failure(
        &self,
        error: NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) -> Status {
        self.invalidation.record_failure(
            &self.session,
            self.diagnostics.as_ref(),
            &error,
            write,
            offset,
            length,
        );
        self.session.byteio_status(error)
    }
}

impl ByteIo for AlignedSession {
    fn size_bytes(&self) -> u64 {
        self.logical_size_bytes
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        byteio_validate_range(self.logical_size_bytes, offset, buffer.len() as u64)?;
        if buffer.is_empty() {
            return Ok(());
        }
        let visible_len = visible_backed_length(self.disk_size_bytes, offset, buffer.len())
            .ok_or(Status::OutOfRange)?;
        let (visible, zero_fill) = buffer.split_at_mut(visible_len);
        if !visible.is_empty() {
            self.session
                .read_at(offset, visible)
                .map_err(|e| self.failure(e, false, offset, visible_len))?;
        }
        zero_fill.fill(0);
        Ok(())
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        let visible_len = self.visible_write(offset, data.len() as u64)? as usize;
        if visible_len == 0 {
            return Ok(());
        }
        self.session
            .write_at(offset, &data[..visible_len])
            .map_err(|e| self.failure(e, true, offset, visible_len))
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        let visible = self.visible_write(offset, length)?;
        if visible == 0 {
            return Ok(());
        }
        self.session
            .fill_range(offset, visible, value)
            .inspect_err(|&status| {
                self.invalidation.record_failure(
                    &self.session,
                    self.diagnostics.as_ref(),
                    &super::diagnostics::diagnostic_error(status),
                    true,
                    offset,
                    usize::try_from(visible).unwrap_or(usize::MAX),
                );
            })
    }

    fn flush(&self) -> Result<(), Status> {
        self.session.flush()
    }
}
