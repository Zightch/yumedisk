use std::fmt;
use std::fs;
use std::marker::PhantomData;
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Weak};
use std::thread;
use std::time::{Duration, Instant};

use backend_rust::BackendError;
use backend_rust::Media;
use cache::Cache;
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;
use network_core::client::SessionMetadata;

use crate::media_bounds::validate_range;

use super::adopted::AdoptedQueue;
use super::cache_io::default_cache_config;
use super::cache_io::map_cache_error_to_backend_error;
use super::cache_io::prepare_cache_temp_dir;
use super::cache_io::read_session_bytes;
use super::cache_io::write_session_bytes;
use super::cache_io::DiskSessionAtIo;
use super::diagnostics::record_cache_failure;
use super::diagnostics::InvalidationDispatch;
use super::diagnostics::MediaDiagnostics;
use super::NetworkCacheDefaults;
use super::NoMediaDiagnostics;

#[cfg(test)]
use super::cache_io::map_network_error_to_backend_error;

use cache::NETWORK_QUIESCE_TIMEOUT as CACHE_QUIESCE_TIMEOUT;

/// Network-backed media shared by both hosts.
///
/// The type parameter selects the host diagnostic sink at assembly time; it
/// carries no data. `NoMediaDiagnostics` is the default for tests.
pub struct NetworkMedia<D: MediaDiagnostics = NoMediaDiagnostics> {
    inner: Arc<NetworkMediaInner>,
    _media_diagnostics: PhantomData<D>,
}

pub(super) struct NetworkMediaInner {
    remote_disk_id: String,
    disk_size_bytes: u64,
    read_only: bool,
    cache_enabled: bool,
    invalidation: Arc<InvalidationDispatch>,
    path: Option<MediaPath>,
    /* 冷拔/停止时置位：Drop 不再等待远端提交，直接丢弃 cache。 */
    discard_pending: AtomicBool,
    /* 外层 Drop 的排空结果；内层 Drop 只据此决定是否需要关闭会话唤醒 worker。 */
    release_drained: AtomicBool,
    /* 系统弹出时从 staging 接管的记录：先排队，交给每盘一个 worker 慢慢写。 */
    adopted: AdoptedQueue,
    diagnostics: Arc<dyn MediaDiagnostics>,
    _diagnostic_registrations: Box<dyn Send + Sync>,
}

pub(super) enum MediaPath {
    Direct {
        session: DiskSession,
    },
    CachedRw {
        session: DiskSession,
        cache: Cache<DiskSessionAtIo>,
        temp_dir: PathBuf,
    },
}

impl<D: MediaDiagnostics> fmt::Debug for NetworkMedia<D> {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("NetworkMedia")
            .field("remote_disk_id", &self.inner.remote_disk_id)
            .field("session_id", &self.inner.session().session_id())
            .field("disk_size_bytes", &self.inner.disk_size_bytes)
            .field("read_only", &self.inner.read_only)
            .field("cache_enabled", &self.inner.cache_enabled)
            .field("adopted_count", &self.inner.adopted.pending())
            .finish()
    }
}

impl NetworkMediaInner {
    fn bind(
        remote_disk_id: impl Into<String>,
        session: DiskSession,
        metadata: SessionMetadata,
        configured_read_only: bool,
        cache_enabled: bool,
        cache_defaults: NetworkCacheDefaults,
        allow_cache_on_read_only: bool,
        diagnostics: Arc<dyn MediaDiagnostics>,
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
        /* Read-only media normally stays Direct: there is no write path, so the
        cache only stores read blocks and the default keeps behavior unchanged.
        `allow_cache_on_read_only` is the explicit test hook for measuring a
        read-only disk through the cached path. `write_locked` below still
        rejects every write before the cache sees it. */
        let cache_enabled = if read_only {
            allow_cache_on_read_only && cache_enabled
        } else {
            cache_enabled
        };
        let diagnostic_session = session.clone();
        let mut cache_diagnostic = None;
        let path = if !cache_enabled {
            MediaPath::Direct { session }
        } else {
            let temp_dir = prepare_cache_temp_dir(&session, &remote_disk_id)
                .map_err(|_| NetworkClientError::InvalidState("cache_temp_dir"))?;
            let config = default_cache_config(cache_defaults, temp_dir.clone());
            let right = DiskSessionAtIo::new(
                session.clone(),
                metadata.disk_size_bytes,
                config.block_size_bytes,
                Arc::clone(&invalidation),
                Arc::clone(&diagnostics),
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
            diagnostics.register_snapshot_providers(diagnostic_session, cache_diagnostic);

        Ok(Self {
            remote_disk_id,
            disk_size_bytes: metadata.disk_size_bytes,
            read_only,
            cache_enabled,
            invalidation,
            path: Some(path),
            discard_pending: AtomicBool::new(false),
            release_drained: AtomicBool::new(false),
            adopted: AdoptedQueue::new(),
            diagnostics,
            _diagnostic_registrations: diagnostic_registrations,
        })
    }

    fn session(&self) -> &DiskSession {
        match self.path.as_ref().expect("network media path should exist") {
            MediaPath::Direct { session } => session,
            MediaPath::CachedRw { session, .. } => session,
        }
    }

    fn read_direct(
        &self,
        session: &DiskSession,
        offset: u64,
        buffer: &mut [u8],
    ) -> Result<(), BackendError> {
        read_session_bytes(
            session,
            &self.invalidation,
            self.diagnostics.as_ref(),
            offset,
            buffer,
        )
    }

    fn write_direct(
        &self,
        session: &DiskSession,
        offset: u64,
        data: &[u8],
    ) -> Result<(), BackendError> {
        write_session_bytes(
            session,
            &self.invalidation,
            self.diagnostics.as_ref(),
            offset,
            data,
        )
    }
}

impl NetworkMediaInner {
    fn size_bytes(&self) -> u64 {
        self.disk_size_bytes
    }

    fn discard_pending(&self) {
        self.discard_pending.store(true, Ordering::Release);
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
                    record_cache_failure(
                        cache,
                        self.diagnostics.as_ref(),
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

    pub(super) fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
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
                    record_cache_failure(
                        cache,
                        self.diagnostics.as_ref(),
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

    fn adopt_pending(
        &self,
        writes: Vec<(u64, Vec<u8>)>,
        weak: Weak<NetworkMediaInner>,
    ) -> Result<usize, BackendError> {
        /* 只读盘没有可移交的写；空接管必须成功，否则系统弹出会被当成失败。 */
        if writes.is_empty() {
            return Ok(0);
        }
        if self.read_only {
            return Err(BackendError::InvalidParameter);
        }
        for (offset, data) in &writes {
            validate_range(self.disk_size_bytes, *offset, data.len())?;
        }
        let count = writes.len();
        self.adopted.enqueue(writes, weak);
        Ok(count)
    }

    fn adopted_count(&self) -> usize {
        self.adopted.pending()
    }

    /* 释放前同步等待接管队列和 cache 排空。这是唯一的排空入口；内层 Drop
       不再重复 flush。返回 false 表示在有限时间内没有排空，内层会关闭会话
       唤醒等待中的 worker。会话已经不可用时不再等待，因为 worker 无法把
       接管记录写到远端。 */
    fn drain_for_release(&self, timeout: Duration) -> bool {
        if self.discard_pending.load(Ordering::Acquire) {
            self.release_drained.store(true, Ordering::Release);
            return true;
        }

        let session_usable = match &self.path {
            Some(MediaPath::Direct { session })
            | Some(MediaPath::CachedRw { session, .. }) => {
                session.is_connection_alive() && session.ensure_usable().is_ok()
            }
            None => false,
        };
        if !session_usable {
            let drained = self.adopted.pending() == 0;
            self.release_drained.store(drained, Ordering::Release);
            return drained;
        }

        let deadline = Instant::now() + timeout;
        while self.adopted.pending() > 0 {
            if Instant::now() >= deadline {
                self.release_drained.store(false, Ordering::Release);
                return false;
            }
            thread::sleep(Duration::from_millis(10));
        }

        let drained = match &self.path {
            Some(MediaPath::CachedRw { cache, .. }) => match cache.flush_and_wait(timeout) {
                Ok(()) => true,
                Err(error) => {
                    record_cache_failure(cache, self.diagnostics.as_ref(), &error, true, 0, 0);
                    false
                }
            },
            Some(MediaPath::Direct { .. }) | None => true,
        };
        self.release_drained.store(drained, Ordering::Release);
        drained
    }
}

impl<D: MediaDiagnostics + Default> NetworkMedia<D> {
    pub fn bind(
        remote_disk_id: impl Into<String>,
        session: DiskSession,
        metadata: SessionMetadata,
        configured_read_only: bool,
        cache_enabled: bool,
        cache_defaults: NetworkCacheDefaults,
    ) -> Result<Self, NetworkClientError> {
        Self::bind_with_cache_policy(
            remote_disk_id,
            session,
            metadata,
            configured_read_only,
            cache_enabled,
            cache_defaults,
            false,
        )
    }

    /// Same as [`Self::bind`], with an explicit opt-in for the read-only cache
    /// path. The default `bind` keeps read-only media on the Direct path; this
    /// constructor exists for the joint-debugging switch that measures a
    /// read-only disk through the cache.
    pub fn bind_with_cache_policy(
        remote_disk_id: impl Into<String>,
        session: DiskSession,
        metadata: SessionMetadata,
        configured_read_only: bool,
        cache_enabled: bool,
        cache_defaults: NetworkCacheDefaults,
        allow_cache_on_read_only: bool,
    ) -> Result<Self, NetworkClientError> {
        let diagnostics: Arc<dyn MediaDiagnostics> = Arc::new(D::default());
        Ok(Self {
            inner: Arc::new(NetworkMediaInner::bind(
                remote_disk_id,
                session,
                metadata,
                configured_read_only,
                cache_enabled,
                cache_defaults,
                allow_cache_on_read_only,
                diagnostics,
            )?),
            _media_diagnostics: PhantomData,
        })
    }
}

impl<D: MediaDiagnostics> NetworkMedia<D> {
    pub fn with_invalidation_handler(self, handler: Arc<dyn Fn() + Send + Sync>) -> Self {
        self.inner.invalidation.set(handler);
        self
    }

    pub fn disk_id(&self) -> &str {
        self.inner.remote_disk_id.as_str()
    }

    pub fn session(&self) -> &DiskSession {
        self.inner.session()
    }

    pub fn read_only(&self) -> bool {
        self.inner.read_only
    }

    pub fn cache_enabled(&self) -> bool {
        self.inner.cache_enabled
    }

    #[cfg(test)]
    fn cache_defaults(&self) -> Option<NetworkCacheDefaults> {
        match self.inner.path.as_ref().expect("network media path should exist") {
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
}

impl<D: MediaDiagnostics> Media for NetworkMedia<D> {
    fn size_bytes(&self) -> u64 {
        self.inner.size_bytes()
    }

    fn discard_pending(&self) {
        self.inner.discard_pending();
    }

    fn cache_busy(&self) -> bool {
        self.inner.cache_busy()
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        self.inner.read_locked(offset, buffer)
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        self.inner.write_locked(offset, data)
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        self.inner.adopt_pending(writes, Arc::downgrade(&self.inner))
    }

    fn adopted_count(&self) -> usize {
        self.inner.adopted_count()
    }
}

impl<D: MediaDiagnostics> Drop for NetworkMedia<D> {
    fn drop(&mut self) {
        /* 释放顺序：媒体还在时先把接管队列和 cache 排空，宿主随后才关闭
           logical session。超时只记录，不阻塞宿主退出。内层 Drop 复用这里
           的结果，不再重复 flush。 */
        if !self.inner.drain_for_release(CACHE_QUIESCE_TIMEOUT) {
            eprintln!(
                "warning: release network media target={} left cache or adopted writes undrained",
                self.inner.remote_disk_id
            );
        }
    }
}

impl Drop for NetworkMediaInner {
    fn drop(&mut self) {
        self.adopted.shutdown();
        let Some(path) = self.path.take() else {
            return;
        };

        let MediaPath::CachedRw {
            session,
            cache,
            temp_dir,
        } = path
        else {
            return;
        };

        if self.discard_pending.load(Ordering::Acquire) {
            /* 用户已经接受丢弃：唤醒等待网络的 worker，直接销毁 cache。
               连接仍然可用时保留逻辑 session，宿主可以在冷拔后直接重挂；
               只有连接已经不可用时才关闭，避免 worker 永久等待。 */
            if !session.is_connection_alive() || session.ensure_usable().is_err() {
                let _ = session.close();
            }
        } else if !self.release_drained.load(Ordering::Acquire) {
            // 外层排空失败或未完成：关闭会话，唤醒等待新绑定的 cache worker，
            // 避免 drop(cache) 永久等待。
            let _ = session.close();
        }

        drop(cache);
        let _ = fs::remove_dir_all(temp_dir);
    }
}

#[cfg(test)]
mod tests;
