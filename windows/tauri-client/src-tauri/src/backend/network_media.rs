use std::fmt;
use std::fs;
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use backend_rust::BackendError;
use backend_rust::Media;
use cache::{AtIo, Cache, CacheConfig, CacheError, RightIoErrorKind, TempBackendKind};
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;
use network_core::client::SessionMetadata;

const CACHE_BLOCK_SIZE_BYTES: u32 = 32 * 1024;
const CACHE_FIFO_CAPACITY_BLOCKS: usize = 1536;
const CACHE_LRU_CAPACITY_BLOCKS: usize = 768;
const CACHE_DIRTY_SCAN_INTERVAL: Duration = Duration::from_millis(500);
const CACHE_TEMP_SLOTS: usize = 384;
const CACHE_TEMP_IO_PARALLELISM: usize = 64;
const CACHE_PRE_WRITE_SLOTS: usize = 768;
const CACHE_PRE_WRITE_TTL: Duration = Duration::from_secs(3);
const CACHE_QUIESCE_TIMEOUT: Duration = Duration::from_secs(5);
const CACHE_TEMP_ROOT_NAME: &str = "yumedisk-network-media";

pub struct NetworkMedia {
    remote_disk_id: String,
    disk_size_bytes: u64,
    read_only: bool,
    invalidation: Arc<InvalidationDispatch>,
    path: Option<MediaPath>,
    _diagnostic_registrations: yddr_product::SnapshotRegistrations,
}

enum MediaPath {
    Bypass {
        session: DiskSession,
    },
    CachedRw {
        session: DiskSession,
        cache: Cache<DiskSessionAtIo>,
        temp_dir: PathBuf,
    },
}

#[derive(Clone)]
struct DiskSessionAtIo {
    session: DiskSession,
    disk_size_bytes: u64,
    logical_size_bytes: u64,
    block_size_bytes: u32,
    invalidation: Arc<InvalidationDispatch>,
}

#[derive(Default)]
struct InvalidationDispatch {
    handler: Mutex<Option<Arc<dyn Fn() + Send + Sync>>>,
    terminal_drop_recorded: AtomicBool,
}

impl fmt::Debug for NetworkMedia {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("NetworkMedia")
            .field("remote_disk_id", &self.remote_disk_id)
            .field("session_id", &self.session().session_id())
            .field("disk_size_bytes", &self.disk_size_bytes)
            .field("read_only", &self.read_only)
            .finish()
    }
}

impl NetworkMedia {
    pub fn bind(
        remote_disk_id: impl Into<String>,
        session: DiskSession,
        metadata: SessionMetadata,
        configured_read_only: bool,
        cache_enabled: bool,
    ) -> Result<Self, NetworkClientError> {
        let remote_disk_id = remote_disk_id.into();
        if remote_disk_id.is_empty() {
            return Err(NetworkClientError::InvalidArgument("remote_disk_id"));
        }
        if metadata.disk_size_bytes == 0 {
            return Err(NetworkClientError::InvalidArgument("disk_size_bytes"));
        }

        let invalidation = Arc::new(InvalidationDispatch::default());
        let read_only = configured_read_only || metadata.read_only;
        let diagnostic_session = session.clone();
        let mut cache_diagnostic = None;
        let path = if read_only || !cache_enabled {
            MediaPath::Bypass { session }
        } else {
            let temp_dir = prepare_cache_temp_dir(&session, &remote_disk_id)
                .map_err(|_| NetworkClientError::InvalidState("cache_temp_dir"))?;
            let config = default_cache_config(temp_dir.clone());
            let right = DiskSessionAtIo::new(
                session.clone(),
                metadata.disk_size_bytes,
                config.block_size_bytes,
                Arc::clone(&invalidation),
            )?;
            let cache =
                Cache::new(config, right).map_err(|_| NetworkClientError::InvalidState("cache"))?;
            cache_diagnostic = Some(cache.diagnostic_handle());
            MediaPath::CachedRw {
                session,
                cache,
                temp_dir,
            }
        };
        let diagnostic_registrations = yddr_product::register_network_media_snapshot_providers(
            diagnostic_session,
            cache_diagnostic,
        );

        Ok(Self {
            remote_disk_id,
            disk_size_bytes: metadata.disk_size_bytes,
            read_only,
            invalidation,
            path: Some(path),
            _diagnostic_registrations: diagnostic_registrations,
        })
    }

    pub fn with_invalidation_handler(self, handler: Arc<dyn Fn() + Send + Sync>) -> Self {
        self.invalidation.set(handler);
        self
    }

    pub fn session(&self) -> &DiskSession {
        match self.path.as_ref().expect("network media path should exist") {
            MediaPath::Bypass { session } => session,
            MediaPath::CachedRw { session, .. } => session,
        }
    }

    #[cfg(test)]
    pub fn cache_enabled(&self) -> bool {
        matches!(
            self.path.as_ref().expect("network media path should exist"),
            MediaPath::CachedRw { .. }
        )
    }
}

impl Media for NetworkMedia {
    fn size_bytes(&self) -> u64 {
        self.disk_size_bytes
    }

    fn cache_busy(&self) -> bool {
        match &self.path {
            Some(MediaPath::CachedRw { cache, .. }) => {
                let activity = cache.activity_snapshot();
                activity.dirty_block_count > 0
                    || activity.active_temp_op_count > 0
                    || activity.pre_write_count > 0
            }
            Some(MediaPath::Bypass { .. }) | None => false,
        }
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        validate_range(self.disk_size_bytes, offset, buffer.len())?;
        if buffer.is_empty() {
            return Ok(());
        }

        match &self.path {
            Some(MediaPath::Bypass { session }) => {
                read_session_bytes(session, &self.invalidation, offset, buffer)
            }
            Some(MediaPath::CachedRw { session, cache, .. }) => {
                let span = yddr_product::start_cache_io(session, false, offset, buffer.len());
                let result = cache.read_locked(offset, buffer);
                yddr_product::finish_cache_operation(span, &result);
                result.map_err(|error| {
                    yddr_product::record_cache_failure(
                        cache.diagnostic_handle(),
                        &error,
                        false,
                        offset,
                        buffer.len(),
                    );
                    map_cache_error_to_backend_error(error)
                })
            }
            None => Err(BackendError::SessionNotOpen),
        }
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        validate_range(self.disk_size_bytes, offset, data.len())?;
        if self.read_only {
            return Err(BackendError::InvalidParameter);
        }
        if data.is_empty() {
            return Ok(());
        }

        match &self.path {
            Some(MediaPath::Bypass { session }) => {
                write_session_bytes(session, &self.invalidation, offset, data)
            }
            Some(MediaPath::CachedRw { session, cache, .. }) => {
                let span = yddr_product::start_cache_io(session, true, offset, data.len());
                let result = cache.write_locked(offset, data);
                yddr_product::finish_cache_operation(span, &result);
                result.map_err(|error| {
                    yddr_product::record_cache_failure(
                        cache.diagnostic_handle(),
                        &error,
                        true,
                        offset,
                        data.len(),
                    );
                    map_cache_error_to_backend_error(error)
                })
            }
            None => Err(BackendError::SessionNotOpen),
        }
    }
}

impl Drop for NetworkMedia {
    fn drop(&mut self) {
        let Some(path) = self.path.take() else {
            return;
        };

        if let MediaPath::CachedRw {
            session,
            cache,
            temp_dir,
        } = path
        {
            if session.ensure_usable().is_ok() {
                let span = yddr_product::start_cache_io(&session, true, 0, 0);
                let result = cache.flush_and_wait(CACHE_QUIESCE_TIMEOUT);
                yddr_product::finish_cache_operation(span, &result);
                if let Err(error) = result {
                    yddr_product::record_cache_failure(
                        cache.diagnostic_handle(),
                        &error,
                        true,
                        0,
                        0,
                    );
                }
            }
            drop(cache);
            let _ = fs::remove_dir_all(temp_dir);
        }
    }
}

impl fmt::Debug for InvalidationDispatch {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("InvalidationDispatch")
            .field(
                "has_handler",
                &self
                    .handler
                    .lock()
                    .expect("invalidation handler poisoned")
                    .is_some(),
            )
            .finish()
    }
}

impl InvalidationDispatch {
    fn set(&self, handler: Arc<dyn Fn() + Send + Sync>) {
        *self.handler.lock().expect("invalidation handler poisoned") = Some(handler);
    }

    fn fire_if_terminal(&self, error: &NetworkClientError) {
        if !is_terminal_media_error(error) {
            return;
        }
        if self
            .terminal_drop_recorded
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            yddr_product::record_terminal_drop_decision(error);
        }
        if let Some(handler) = self
            .handler
            .lock()
            .expect("invalidation handler poisoned")
            .as_ref()
            .cloned()
        {
            handler();
        }
    }
}

impl DiskSessionAtIo {
    fn new(
        session: DiskSession,
        disk_size_bytes: u64,
        block_size_bytes: u32,
        invalidation: Arc<InvalidationDispatch>,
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

        let end = offset
            .checked_add(
                u64::try_from(length).map_err(|_| CacheError::InvalidRange { offset, length })?,
            )
            .ok_or(CacheError::InvalidRange { offset, length })?;
        if end > self.logical_size_bytes {
            return Err(CacheError::InvalidRange { offset, length });
        }
        Ok(())
    }
}

impl AtIo for DiskSessionAtIo {
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        self.validate_request(offset, buffer.len())?;
        let visible_len = visible_disk_backed_length(self.disk_size_bytes, offset, buffer.len());
        let (visible, zero_fill) = buffer.split_at_mut(visible_len);
        if !visible.is_empty() {
            read_session_bytes_for_cache(&self.session, &self.invalidation, offset, visible)?;
        }
        zero_fill.fill(0);
        Ok(())
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        self.validate_request(offset, data.len())?;
        let visible_len = visible_disk_backed_length(self.disk_size_bytes, offset, data.len());
        if visible_len == 0 {
            return Ok(());
        }
        write_session_bytes_for_cache(
            &self.session,
            &self.invalidation,
            offset,
            &data[..visible_len],
        )
    }
}

fn default_cache_config(temp_dir: PathBuf) -> CacheConfig {
    CacheConfig {
        fifo_capacity_blocks: CACHE_FIFO_CAPACITY_BLOCKS,
        lru_capacity_blocks: CACHE_LRU_CAPACITY_BLOCKS,
        block_size_bytes: CACHE_BLOCK_SIZE_BYTES,
        dirty_scan_interval: CACHE_DIRTY_SCAN_INTERVAL,
        temp_io_parallelism: CACHE_TEMP_IO_PARALLELISM,
        pre_write_slots: CACHE_PRE_WRITE_SLOTS,
        pre_write_ttl: CACHE_PRE_WRITE_TTL,
        temp_backend: TempBackendKind::Memory,
        temp_slots: CACHE_TEMP_SLOTS,
        temp_dir,
    }
}

fn prepare_cache_temp_dir(session: &DiskSession, remote_disk_id: &str) -> std::io::Result<PathBuf> {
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

fn validate_range(disk_size_bytes: u64, offset: u64, length: usize) -> Result<(), BackendError> {
    let end = offset
        .checked_add(u64::try_from(length).map_err(|_| BackendError::InvalidParameter)?)
        .ok_or(BackendError::InvalidParameter)?;
    if end > disk_size_bytes {
        return Err(BackendError::InvalidParameter);
    }
    Ok(())
}

fn align_up_capacity_bytes(size_bytes: u64, alignment_bytes: u64) -> Option<u64> {
    if alignment_bytes == 0 || size_bytes == 0 {
        return Some(size_bytes);
    }

    let remainder = size_bytes % alignment_bytes;
    if remainder == 0 {
        return Some(size_bytes);
    }

    size_bytes.checked_add(alignment_bytes - remainder)
}

fn visible_disk_backed_length(disk_size_bytes: u64, offset: u64, request_length: usize) -> usize {
    if request_length == 0 || offset >= disk_size_bytes {
        return 0;
    }

    (disk_size_bytes - offset).min(request_length as u64) as usize
}

fn read_session_bytes(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    offset: u64,
    buffer: &mut [u8],
) -> Result<(), BackendError> {
    let span = yddr_product::start_network_io(session, false, offset, buffer.len());
    let result = session.read_at(offset, buffer);
    yddr_product::finish_network_operation(span, &result);
    if let Err(error) = result {
        yddr_product::record_network_io_failure(session, &error, false, offset, buffer.len());
        invalidation.fire_if_terminal(&error);
        return Err(map_network_error_to_backend_error(error));
    }
    Ok(())
}

fn write_session_bytes(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    offset: u64,
    data: &[u8],
) -> Result<(), BackendError> {
    let span = yddr_product::start_network_io(session, true, offset, data.len());
    let result = session.write_at(offset, data);
    yddr_product::finish_network_operation(span, &result);
    if let Err(error) = result {
        yddr_product::record_network_io_failure(session, &error, true, offset, data.len());
        invalidation.fire_if_terminal(&error);
        return Err(map_network_error_to_backend_error(error));
    }
    Ok(())
}

fn read_session_bytes_for_cache(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    offset: u64,
    buffer: &mut [u8],
) -> Result<(), CacheError> {
    let span = yddr_product::start_network_io(session, false, offset, buffer.len());
    let result = session.read_at(offset, buffer);
    yddr_product::finish_network_operation(span, &result);
    if let Err(error) = result {
        yddr_product::record_network_io_failure(session, &error, false, offset, buffer.len());
        invalidation.fire_if_terminal(&error);
        return Err(map_network_error_to_cache_error("read_at", error));
    }
    Ok(())
}

fn write_session_bytes_for_cache(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    offset: u64,
    data: &[u8],
) -> Result<(), CacheError> {
    let span = yddr_product::start_network_io(session, true, offset, data.len());
    let result = session.write_at(offset, data);
    yddr_product::finish_network_operation(span, &result);
    if let Err(error) = result {
        yddr_product::record_network_io_failure(session, &error, true, offset, data.len());
        invalidation.fire_if_terminal(&error);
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
        | NetworkClientError::Unimplemented(_) => RightIoErrorKind::Unavailable,
    };

    CacheError::RightIo {
        operation,
        kind,
        detail: error.to_string(),
    }
}

fn map_cache_error_to_backend_error(error: CacheError) -> BackendError {
    match error {
        CacheError::RightIo {
            kind: RightIoErrorKind::Unavailable,
            ..
        }
        | CacheError::Stopped => BackendError::SessionNotOpen,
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
        | CacheError::NotImplemented => BackendError::InvalidParameter,
    }
}

fn map_network_error_to_backend_error(error: NetworkClientError) -> BackendError {
    match error {
        NetworkClientError::InvalidArgument(_)
        | NetworkClientError::InvalidState(_)
        | NetworkClientError::OpenRejected
        | NetworkClientError::InvalidIo(_)
        | NetworkClientError::IoFailed => BackendError::InvalidParameter,
        NetworkClientError::SessionUnavailable
        | NetworkClientError::UnauthorizedDisk { .. }
        | NetworkClientError::AlreadyConnected
        | NetworkClientError::PendingRequestConflict { .. }
        | NetworkClientError::UnknownPendingRequest { .. }
        | NetworkClientError::Protocol(_)
        | NetworkClientError::Transport(_)
        | NetworkClientError::Crypto(_)
        | NetworkClientError::Unimplemented(_) => BackendError::SessionNotOpen,
    }
}

fn is_terminal_media_error(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::SessionUnavailable
            | NetworkClientError::Transport(_)
            | NetworkClientError::Protocol(_)
    )
}

#[cfg(test)]
#[path = "network_media_test.rs"]
mod tests;
