use std::sync::Arc;

use cache::AtIo;
use cache::AtIoError;
use cache::CacheError;
use network_core::DiskSession;
use network_core::NetworkClientError;

use crate::media_bounds::align_up_capacity_bytes;
use crate::media_bounds::range_end;
use crate::media_bounds::visible_backed_length;

use super::diagnostics::InvalidationDispatch;
use super::diagnostics::MediaDiagnostics;

pub(super) struct DiskSessionAtIo {
    session: DiskSession,
    disk_size_bytes: u64,
    logical_size_bytes: u64,
    invalidation: Arc<InvalidationDispatch>,
    diagnostics: Arc<dyn MediaDiagnostics>,
}

fn invalid_range(offset: u64, length: usize) -> AtIoError {
    AtIoError::InvalidInput(format!("offset={offset}, length={length}"))
}

impl DiskSessionAtIo {
    pub(super) fn new(
        session: DiskSession,
        disk_size_bytes: u64,
        block_size_bytes: u32,
        invalidation: Arc<InvalidationDispatch>,
        diagnostics: Arc<dyn MediaDiagnostics>,
    ) -> Result<Self, NetworkClientError> {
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

    fn validate_request(&self, offset: u64, length: usize) -> Result<(), AtIoError> {
        let end = range_end(offset, length).ok_or_else(|| invalid_range(offset, length))?;
        if end > self.logical_size_bytes {
            return Err(invalid_range(offset, length));
        }
        Ok(())
    }
}

impl AtIo for DiskSessionAtIo {
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), AtIoError> {
        self.validate_request(offset, buffer.len())?;
        let visible_len = visible_backed_length(self.disk_size_bytes, offset, buffer.len())
            .ok_or_else(|| invalid_range(offset, buffer.len()))?;
        let (visible, zero_fill) = buffer.split_at_mut(visible_len);
        if !visible.is_empty() {
            read_session_bytes(
                &self.session,
                &self.invalidation,
                self.diagnostics.as_ref(),
                offset,
                visible,
            )
            .map_err(map_network_error_to_cache_error)?;
        }
        zero_fill.fill(0);
        Ok(())
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), AtIoError> {
        self.validate_request(offset, data.len())?;
        let visible_len = visible_backed_length(self.disk_size_bytes, offset, data.len())
            .ok_or_else(|| invalid_range(offset, data.len()))?;
        if visible_len == 0 {
            return Ok(());
        }
        write_session_bytes(
            &self.session,
            &self.invalidation,
            self.diagnostics.as_ref(),
            offset,
            &data[..visible_len],
        )
        .map_err(map_network_error_to_cache_error)
    }
}

pub(super) fn read_session_bytes(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    buffer: &mut [u8],
) -> Result<(), NetworkClientError> {
    if let Err(error) = session.read_at(offset, buffer) {
        diagnostics.record_network_io_failure(session, &error, false, offset, buffer.len());
        invalidation.fire_if_terminal(session, &error, diagnostics);
        return Err(error);
    }
    Ok(())
}

pub(super) fn write_session_bytes(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    data: &[u8],
) -> Result<(), NetworkClientError> {
    if let Err(error) = session.write_at(offset, data) {
        diagnostics.record_network_io_failure(session, &error, true, offset, data.len());
        invalidation.fire_if_terminal(session, &error, diagnostics);
        return Err(error);
    }
    Ok(())
}

fn map_network_error_to_cache_error(error: NetworkClientError) -> AtIoError {
    if session_unavailable(&error) {
        AtIoError::Unavailable(error.to_string())
    } else {
        AtIoError::InvalidInput(error.to_string())
    }
}

pub(super) fn map_cache_error_to_backend_error(error: CacheError) -> backend_rust::BackendError {
    match error {
        CacheError::BackendIo {
            source: AtIoError::Unavailable(_),
            ..
        }
        | CacheError::Stopped => backend_rust::BackendError::SessionNotOpen,
        _ => backend_rust::BackendError::InvalidParameter,
    }
}

pub(super) fn map_network_error_to_backend_error(
    error: NetworkClientError,
) -> backend_rust::BackendError {
    if session_unavailable(&error) {
        backend_rust::BackendError::SessionNotOpen
    } else {
        backend_rust::BackendError::InvalidParameter
    }
}

fn session_unavailable(error: &NetworkClientError) -> bool {
    match error {
        NetworkClientError::InvalidArgument(_)
        | NetworkClientError::InvalidState(_)
        | NetworkClientError::OpenRejected
        | NetworkClientError::InvalidIo(_)
        | NetworkClientError::IoFailed => false,
        NetworkClientError::SessionUnavailable
        | NetworkClientError::UnauthorizedDisk { .. }
        | NetworkClientError::Protocol(_)
        | NetworkClientError::Transport(_)
        | NetworkClientError::Crypto(_)
        | NetworkClientError::CompressionVersionMismatch => true,
    }
}
