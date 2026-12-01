use std::sync::Arc;

use cache::AtIo;
use cache::CacheConfig;
use cache::CacheError;
use cache::RightIoErrorKind;
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;

use crate::media_bounds::align_up_capacity_bytes;
use crate::media_bounds::range_end;
use crate::media_bounds::visible_backed_length;

use super::diagnostics::InvalidationDispatch;
use super::diagnostics::MediaDiagnostics;
use super::NetworkCacheDefaults;

pub(super) struct DiskSessionAtIo {
    session: DiskSession,
    disk_size_bytes: u64,
    logical_size_bytes: u64,
    block_size_bytes: u32,
    invalidation: Arc<InvalidationDispatch>,
    diagnostics: Arc<dyn MediaDiagnostics>,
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
            block_size_bytes,
            invalidation,
            diagnostics,
        })
    }

    fn validate_request(&self, offset: u64, length: usize) -> Result<(), CacheError> {
        let end = range_end(offset, length).ok_or(CacheError::InvalidRange { offset, length })?;
        if end > self.logical_size_bytes {
            return Err(CacheError::InvalidRange { offset, length });
        }
        Ok(())
    }
}

impl AtIo for DiskSessionAtIo {
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        self.validate_request(offset, buffer.len())?;
        let visible_len = visible_backed_length(self.disk_size_bytes, offset, buffer.len())
            .ok_or(CacheError::InvalidRange {
                offset,
                length: buffer.len(),
            })?;
        let (visible, zero_fill) = buffer.split_at_mut(visible_len);
        if !visible.is_empty() {
            read_session_bytes_for_cache(
                &self.session,
                &self.invalidation,
                self.diagnostics.as_ref(),
                offset,
                visible,
            )?;
        }
        zero_fill.fill(0);
        Ok(())
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        self.validate_request(offset, data.len())?;
        let visible_len = visible_backed_length(self.disk_size_bytes, offset, data.len()).ok_or(
            CacheError::InvalidRange {
                offset,
                length: data.len(),
            },
        )?;
        if visible_len == 0 {
            return Ok(());
        }
        write_session_bytes_for_cache(
            &self.session,
            &self.invalidation,
            self.diagnostics.as_ref(),
            offset,
            &data[..visible_len],
        )
    }
}

pub(super) fn default_cache_config(cache_defaults: NetworkCacheDefaults) -> CacheConfig {
    CacheConfig {
        fifo_capacity_blocks: cache_defaults.fifo_capacity_blocks,
        lru_capacity_blocks: cache_defaults.lru_capacity_blocks,
        block_size_bytes: cache_defaults.block_size_bytes,
        dirty_scan_interval: cache_defaults.dirty_scan_interval,
        flush_io_parallelism: cache_defaults.flush_io_parallelism,
        flush_merge_ttl: cache_defaults.flush_merge_ttl,
        flush_pending_limit_bytes: cache_defaults.flush_pending_limit_bytes,
        flush_batch_max_bytes: cache_defaults.flush_batch_max_bytes,
        readahead_bytes: cache_defaults.readahead_bytes,
        large_read_bypass_bytes: cache_defaults.large_read_bypass_bytes,
        large_write_bypass_bytes: cache_defaults.large_write_bypass_bytes,
    }
}

pub(super) fn read_session_bytes(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    buffer: &mut [u8],
) -> Result<(), backend_rust::BackendError> {
    if let Err(error) = session.read_at(offset, buffer) {
        diagnostics.record_network_io_failure(session, &error, false, offset, buffer.len());
        invalidation.fire_if_terminal(session, &error, diagnostics);
        return Err(map_network_error_to_backend_error(error));
    }
    Ok(())
}

pub(super) fn write_session_bytes(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    data: &[u8],
) -> Result<(), backend_rust::BackendError> {
    if let Err(error) = session.write_at(offset, data) {
        diagnostics.record_network_io_failure(session, &error, true, offset, data.len());
        invalidation.fire_if_terminal(session, &error, diagnostics);
        return Err(map_network_error_to_backend_error(error));
    }
    Ok(())
}

fn read_session_bytes_for_cache(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    buffer: &mut [u8],
) -> Result<(), CacheError> {
    if let Err(error) = session.read_at(offset, buffer) {
        diagnostics.record_network_io_failure(session, &error, false, offset, buffer.len());
        invalidation.fire_if_terminal(session, &error, diagnostics);
        return Err(map_network_error_to_cache_error("read_at", error));
    }
    Ok(())
}

fn write_session_bytes_for_cache(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    data: &[u8],
) -> Result<(), CacheError> {
    if let Err(error) = session.write_at(offset, data) {
        diagnostics.record_network_io_failure(session, &error, true, offset, data.len());
        invalidation.fire_if_terminal(session, &error, diagnostics);
        return Err(map_network_error_to_cache_error("write_at", error));
    }
    Ok(())
}

fn map_network_error_to_cache_error(
    operation: &'static str,
    error: NetworkClientError,
) -> CacheError {
    let kind = match error {
        NetworkClientError::InvalidArgument(_)
        | NetworkClientError::InvalidState(_)
        | NetworkClientError::OpenRejected
        | NetworkClientError::InvalidIo(_)
        | NetworkClientError::IoFailed => RightIoErrorKind::InvalidInput,
        NetworkClientError::SessionUnavailable
        | NetworkClientError::UnauthorizedDisk { .. }
        | NetworkClientError::AlreadyConnected
        | NetworkClientError::PendingRequestConflict { .. }
        | NetworkClientError::UnknownPendingRequest { .. }
        | NetworkClientError::Protocol(_)
        | NetworkClientError::Transport(_)
        | NetworkClientError::Crypto(_)
        | NetworkClientError::Unimplemented(_)
        | NetworkClientError::CompressionVersionMismatch => RightIoErrorKind::Unavailable,
    };

    CacheError::RightIo {
        operation,
        kind,
        detail: error.to_string(),
    }
}

pub(super) fn map_cache_error_to_backend_error(
    error: CacheError,
) -> backend_rust::BackendError {
    match error {
        CacheError::RightIo {
            kind: RightIoErrorKind::Unavailable,
            ..
        }
        | CacheError::Stopped => backend_rust::BackendError::SessionNotOpen,
        CacheError::InvalidConfig(_)
        | CacheError::InvalidRange { .. }
        | CacheError::BufferTooSmall { .. }
        | CacheError::ArithmeticOverflow(_)
        | CacheError::InvalidBlockDataLength { .. }
        | CacheError::InvalidValidLength { .. }
        | CacheError::RightIo { .. }
        | CacheError::TimedOut { .. }
        | CacheError::ResidentBlockAlreadyExists { .. }
        | CacheError::InvariantViolation(_)
        | CacheError::NotImplemented => backend_rust::BackendError::InvalidParameter,
    }
}

pub(super) fn map_network_error_to_backend_error(
    error: NetworkClientError,
) -> backend_rust::BackendError {
    match error {
        NetworkClientError::InvalidArgument(_)
        | NetworkClientError::InvalidState(_)
        | NetworkClientError::OpenRejected
        | NetworkClientError::InvalidIo(_)
        | NetworkClientError::IoFailed => backend_rust::BackendError::InvalidParameter,
        NetworkClientError::SessionUnavailable
        | NetworkClientError::UnauthorizedDisk { .. }
        | NetworkClientError::AlreadyConnected
        | NetworkClientError::PendingRequestConflict { .. }
        | NetworkClientError::UnknownPendingRequest { .. }
        | NetworkClientError::Protocol(_)
        | NetworkClientError::Transport(_)
        | NetworkClientError::Crypto(_)
        | NetworkClientError::Unimplemented(_)
        | NetworkClientError::CompressionVersionMismatch => backend_rust::BackendError::SessionNotOpen,
    }
}
