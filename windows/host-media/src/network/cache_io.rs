use std::fs;
use std::path::PathBuf;
use std::sync::Arc;

use cache::AtIo;
use cache::CacheConfig;
use cache::CacheError;
use cache::RightIoErrorKind;
use cache::TempBackendKind;
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;

use crate::media_bounds::align_up_capacity_bytes;
use crate::media_bounds::range_end;
use crate::media_bounds::visible_backed_length;

use super::diagnostics::InvalidationDispatch;
use super::diagnostics::MediaDiagnostics;
use super::NetworkCacheDefaults;

use cache::NETWORK_TEMP_ROOT_NAME as CACHE_TEMP_ROOT_NAME;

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

    fn block_size_usize(&self) -> usize {
        self.block_size_bytes as usize
    }

    fn validate_request(&self, offset: u64, length: usize) -> Result<(), CacheError> {
        let block_size = self.block_size_usize();
        if offset % u64::from(self.block_size_bytes) != 0 || length != block_size {
            return Err(CacheError::MisalignedRightIo {
                offset,
                length,
                block_size,
            });
        }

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

pub(super) fn default_cache_config(
    cache_defaults: NetworkCacheDefaults,
    temp_dir: PathBuf,
) -> CacheConfig {
    CacheConfig {
        fifo_capacity_blocks: cache_defaults.fifo_capacity_blocks,
        lru_capacity_blocks: cache_defaults.lru_capacity_blocks,
        block_size_bytes: cache_defaults.block_size_bytes,
        dirty_scan_interval: cache_defaults.dirty_scan_interval,
        temp_io_parallelism: cache_defaults.temp_io_parallelism,
        pre_write_slots: cache_defaults.pre_write_slots,
        pre_write_ttl: cache_defaults.pre_write_ttl,
        temp_backend: TempBackendKind::Memory,
        temp_slots: cache_defaults.temp_slots,
        temp_dir,
    }
}

pub(super) fn prepare_cache_temp_dir(
    session: &DiskSession,
    remote_disk_id: &str,
) -> std::io::Result<PathBuf> {
    let server_address = sanitize_path_component(session.connection().server_url().address());
    let remote_disk_id = sanitize_path_component(remote_disk_id);
    let path = std::env::temp_dir()
        .join(CACHE_TEMP_ROOT_NAME)
        .join(server_address)
        .join(remote_disk_id);
    let _ = fs::remove_dir_all(&path);
    fs::create_dir_all(&path)?;
    Ok(path)
}

fn sanitize_path_component(value: &str) -> String {
    let mut output = String::with_capacity(value.len().max(1));
    for ch in value.chars() {
        let is_invalid =
            ch.is_control() || matches!(ch, '<' | '>' | ':' | '"' | '/' | '\\' | '|' | '?' | '*');
        output.push(if is_invalid { '_' } else { ch });
    }
    if output.is_empty() {
        output.push('_');
    }
    output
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
        | CacheError::MisalignedRightIo { .. }
        | CacheError::TempIo { .. }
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
