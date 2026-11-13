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
const CACHE_DIRTY_SCAN_INTERVAL: Duration = Duration::from_millis(50);
const CACHE_TEMP_SLOTS: usize = 384;
const CACHE_TEMP_IO_PARALLELISM: usize = 64;
const CACHE_PRE_WRITE_SLOTS: usize = 768;
const CACHE_PRE_WRITE_TTL: Duration = Duration::from_secs(3);
const CACHE_QUIESCE_TIMEOUT: Duration = Duration::from_secs(5);
const CACHE_TEMP_ROOT_NAME: &str = "yumedisk-network-media";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NetworkCacheDefaults {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub temp_io_parallelism: usize,
    pub temp_slots: usize,
    pub pre_write_slots: usize,
    pub pre_write_ttl: Duration,
}

impl Default for NetworkCacheDefaults {
    fn default() -> Self {
        Self {
            fifo_capacity_blocks: CACHE_FIFO_CAPACITY_BLOCKS,
            lru_capacity_blocks: CACHE_LRU_CAPACITY_BLOCKS,
            block_size_bytes: CACHE_BLOCK_SIZE_BYTES,
            dirty_scan_interval: CACHE_DIRTY_SCAN_INTERVAL,
            temp_io_parallelism: CACHE_TEMP_IO_PARALLELISM,
            temp_slots: CACHE_TEMP_SLOTS,
            pre_write_slots: CACHE_PRE_WRITE_SLOTS,
            pre_write_ttl: CACHE_PRE_WRITE_TTL,
        }
    }
}

pub struct NetworkMedia {
    disk_id: String,
    disk_size_bytes: u64,
    read_only: bool,
    cache_enabled: bool,
    invalidation: Arc<InvalidationDispatch>,
    path: Option<MediaPath>,
    _diagnostic_registrations: crate::diagnostics::SnapshotRegistrations,
}

enum MediaPath {
    Direct {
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
            .field("disk_id", &self.disk_id)
            .field("session_id", &self.session().session_id())
            .field("disk_size_bytes", &self.disk_size_bytes)
            .field("read_only", &self.read_only)
            .field("cache_enabled", &self.cache_enabled)
            .finish()
    }
}

impl NetworkMedia {
    pub fn bind(
        disk_id: impl Into<String>,
        session: DiskSession,
        metadata: SessionMetadata,
        cache_enabled: bool,
        cache_defaults: NetworkCacheDefaults,
    ) -> Result<Self, NetworkClientError> {
        let disk_id = disk_id.into();
        if disk_id.is_empty() {
            return Err(NetworkClientError::InvalidArgument("disk_id"));
        }
        if metadata.disk_size_bytes == 0 {
            return Err(NetworkClientError::InvalidArgument("disk_size_bytes"));
        }

        let invalidation = Arc::new(InvalidationDispatch::default());
        let read_only = metadata.read_only;
        let cache_enabled = !read_only && cache_enabled;
        let diagnostic_session = session.clone();
        let mut cache_diagnostic = None;
        let path = if !cache_enabled {
            MediaPath::Direct { session }
        } else {
            let temp_dir = prepare_cache_temp_dir(&session, &disk_id)
                .map_err(|_| NetworkClientError::InvalidState("cache_temp_dir"))?;
            let config = default_cache_config(cache_defaults, temp_dir.clone());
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
        let diagnostic_registrations =
            crate::diagnostics::register_network_media_snapshot_providers(
                diagnostic_session,
                cache_diagnostic,
            );

        Ok(Self {
            disk_id,
            disk_size_bytes: metadata.disk_size_bytes,
            read_only,
            cache_enabled,
            invalidation,
            path: Some(path),
            _diagnostic_registrations: diagnostic_registrations,
        })
    }

    pub fn with_invalidation_handler(self, handler: Arc<dyn Fn() + Send + Sync>) -> Self {
        self.invalidation.set(handler);
        self
    }

    pub fn disk_id(&self) -> &str {
        self.disk_id.as_str()
    }

    pub fn session(&self) -> &DiskSession {
        match self.path.as_ref().expect("network media path should exist") {
            MediaPath::Direct { session } => session,
            MediaPath::CachedRw { session, .. } => session,
        }
    }

    pub fn read_only(&self) -> bool {
        self.read_only
    }

    pub fn cache_enabled(&self) -> bool {
        self.cache_enabled
    }

    #[cfg(test)]
    fn cache_defaults(&self) -> Option<NetworkCacheDefaults> {
        match self.path.as_ref().expect("network media path should exist") {
            MediaPath::Direct { .. } => None,
            MediaPath::CachedRw { cache, .. } => {
                let config = cache.config();
                Some(NetworkCacheDefaults {
                    fifo_capacity_blocks: config.fifo_capacity_blocks,
                    lru_capacity_blocks: config.lru_capacity_blocks,
                    block_size_bytes: config.block_size_bytes,
                    dirty_scan_interval: config.dirty_scan_interval,
                    temp_io_parallelism: config.temp_io_parallelism,
                    temp_slots: config.temp_slots,
                    pre_write_slots: config.pre_write_slots,
                    pre_write_ttl: config.pre_write_ttl,
                })
            }
        }
    }

    fn read_direct(
        &self,
        session: &DiskSession,
        offset: u64,
        buffer: &mut [u8],
    ) -> Result<(), BackendError> {
        read_session_bytes(session, &self.invalidation, offset, buffer)
    }

    fn write_direct(
        &self,
        session: &DiskSession,
        offset: u64,
        data: &[u8],
    ) -> Result<(), BackendError> {
        write_session_bytes(session, &self.invalidation, offset, data)
    }
}

impl Media for NetworkMedia {
    fn size_bytes(&self) -> u64 {
        self.disk_size_bytes
    }

    fn cache_busy(&self) -> bool {
        match &self.path {
            Some(MediaPath::CachedRw { cache, .. }) => cache.activity_snapshot().is_busy(),
            Some(MediaPath::Direct { .. }) | None => false,
        }
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        validate_range(self.disk_size_bytes, offset, buffer.len())?;
        if buffer.is_empty() {
            return Ok(());
        }

        match &self.path {
            Some(MediaPath::Direct { session }) => self.read_direct(session, offset, buffer),
            Some(MediaPath::CachedRw { cache, .. }) => {
                cache.read_locked(offset, buffer).map_err(|error| {
                    crate::diagnostics::record_cache_failure(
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
            Some(MediaPath::Direct { session }) => self.write_direct(session, offset, data),
            Some(MediaPath::CachedRw { cache, .. }) => {
                cache.write_locked(offset, data).map_err(|error| {
                    crate::diagnostics::record_cache_failure(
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
            if session.is_connection_alive()
                && session.ensure_usable().is_ok()
                && let Err(error) = cache.flush_and_wait(CACHE_QUIESCE_TIMEOUT)
            {
                crate::diagnostics::record_cache_failure(
                    cache.diagnostic_handle(),
                    &error,
                    true,
                    0,
                    0,
                );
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
            crate::diagnostics::record_terminal_drop_decision(error);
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

fn default_cache_config(cache_defaults: NetworkCacheDefaults, temp_dir: PathBuf) -> CacheConfig {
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

fn prepare_cache_temp_dir(session: &DiskSession, disk_id: &str) -> std::io::Result<PathBuf> {
    let server_address = sanitize_path_component(session.connection().server_url().address());
    let disk_id = sanitize_path_component(disk_id);
    let path = std::env::temp_dir()
        .join(CACHE_TEMP_ROOT_NAME)
        .join(server_address)
        .join(disk_id);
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
    if let Err(error) = session.read_at(offset, buffer) {
        crate::diagnostics::record_network_io_failure(session, &error, false, offset, buffer.len());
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
    if let Err(error) = session.write_at(offset, data) {
        crate::diagnostics::record_network_io_failure(session, &error, true, offset, data.len());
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
    if let Err(error) = session.read_at(offset, buffer) {
        crate::diagnostics::record_network_io_failure(session, &error, false, offset, buffer.len());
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
    if let Err(error) = session.write_at(offset, data) {
        crate::diagnostics::record_network_io_failure(session, &error, true, offset, data.len());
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
        | NetworkClientError::Unimplemented(_)
        | NetworkClientError::CompressionVersionMismatch => RightIoErrorKind::Unavailable,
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
        | NetworkClientError::Unimplemented(_)
        | NetworkClientError::CompressionVersionMismatch => BackendError::SessionNotOpen,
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
