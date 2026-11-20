use std::collections::VecDeque;
use std::fmt;
use std::fs;
use std::marker::PhantomData;
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Condvar, Mutex, Weak};
use std::thread;
use std::time::{Duration, Instant};

use backend_rust::BackendError;
use backend_rust::Media;
use cache::{
    AtIo, Cache, CacheConfig, CacheDiagnosticHandle, CacheError, RightIoErrorKind, TempBackendKind,
};
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;
use network_core::client::SessionMetadata;

pub use cache::NetworkCacheDefaults;

use cache::NETWORK_QUIESCE_TIMEOUT as CACHE_QUIESCE_TIMEOUT;
use cache::NETWORK_TEMP_ROOT_NAME as CACHE_TEMP_ROOT_NAME;

/// Host-owned diagnostic sink for the network media data plane.
///
/// Hosts keep their YDDR dependency in their own crate and implement this trait
/// to register snapshot providers and record failures. `NoMediaDiagnostics`
/// keeps host tests and non-Windows builds free of diagnostic work.
pub trait MediaDiagnostics: Send + Sync + 'static {
    fn register_snapshot_providers(
        &self,
        session: DiskSession,
        cache: Option<CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync>;

    fn record_cache_failure(
        &self,
        cache: CacheDiagnosticHandle,
        error: &CacheError,
        write: bool,
        offset: u64,
        length: usize,
    );

    fn record_network_io_failure(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    );

    fn record_terminal_drop_decision(&self, error: &NetworkClientError);
}

/// Diagnostic sink used by tests and hosts without a diagnostic framework.
#[derive(Default)]
pub struct NoMediaDiagnostics;

impl MediaDiagnostics for NoMediaDiagnostics {
    fn register_snapshot_providers(
        &self,
        session: DiskSession,
        cache: Option<CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync> {
        let _ = (session, cache);
        Box::new(())
    }

    fn record_cache_failure(
        &self,
        cache: CacheDiagnosticHandle,
        error: &CacheError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        let _ = (cache, error, write, offset, length);
    }

    fn record_network_io_failure(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        let _ = (session, error, write, offset, length);
    }

    fn record_terminal_drop_decision(&self, error: &NetworkClientError) {
        let _ = error;
    }
}

/// Network-backed media shared by both hosts.
///
/// The type parameter selects the host diagnostic sink at assembly time; it
/// carries no data. `NoMediaDiagnostics` is the default for tests.
pub struct NetworkMedia<D: MediaDiagnostics = NoMediaDiagnostics> {
    inner: Arc<NetworkMediaInner>,
    _media_diagnostics: PhantomData<D>,
}

struct NetworkMediaInner {
    remote_disk_id: String,
    disk_size_bytes: u64,
    read_only: bool,
    cache_enabled: bool,
    invalidation: Arc<InvalidationDispatch>,
    path: Option<MediaPath>,
    /* 冷拔/停止时置位：Drop 不再等待远端提交，直接丢弃 cache。 */
    discard_pending: AtomicBool,
    /* 系统弹出时从 staging 接管的记录：先排队，交给每盘一个 worker 慢慢写。 */
    adopted: AdoptedQueue,
    diagnostics: Arc<dyn MediaDiagnostics>,
    _diagnostic_registrations: Box<dyn Send + Sync>,
}

/* 接管缓冲。只保存“已 ack、未提交”的记录；worker 逐条写回 media。
   与 cache 的脏块各自独立：cache_busy() 不看这里，adopted_count() 也不看 cache。 */
struct AdoptedQueue {
    state: Arc<AdoptedQueueState>,
    thread: Mutex<Option<thread::JoinHandle<()>>>,
}

struct AdoptedQueueState {
    queue: Mutex<VecDeque<(u64, Vec<u8>)>>,
    changed: Condvar,
    stop: AtomicBool,
    pending: AtomicUsize,
}

impl AdoptedQueue {
    fn new() -> Self {
        Self {
            state: Arc::new(AdoptedQueueState {
                queue: Mutex::new(VecDeque::new()),
                changed: Condvar::new(),
                stop: AtomicBool::new(false),
                pending: AtomicUsize::new(0),
            }),
            thread: Mutex::new(None),
        }
    }

    fn pending(&self) -> usize {
        self.state.pending.load(Ordering::Acquire)
    }

    fn enqueue(&self, writes: Vec<(u64, Vec<u8>)>, weak: Weak<NetworkMediaInner>) {
        let count = writes.len();
        {
            let mut queue = self.state.queue.lock().expect("adopted queue poisoned");
            queue.extend(writes);
        }
        if count == 0 {
            return;
        }
        self.state.pending.fetch_add(count, Ordering::AcqRel);
        self.state.changed.notify_all();
        self.ensure_worker(weak);
    }

    fn ensure_worker(&self, weak: Weak<NetworkMediaInner>) {
        let mut slot = self.thread.lock().expect("adopted worker poisoned");
        if slot.is_some() {
            return;
        }
        let state = Arc::clone(&self.state);
        *slot = Some(thread::spawn(move || run_adopted_worker(state, weak)));
    }

    fn shutdown(&self) {
        self.state.stop.store(true, Ordering::Release);
        self.state.changed.notify_all();
    }
}

/* worker 只持有 Weak：媒体 Drop 时强引用归零，worker 在下一轮 upgrade 失败后退出。
   等待期间不持有 Inner（只拿队列的 Arc），否则 Drop 永远不会发生。 */
fn run_adopted_worker(state: Arc<AdoptedQueueState>, weak: Weak<NetworkMediaInner>) {
    loop {
        let item = {
            let mut queue = state.queue.lock().expect("adopted queue poisoned");
            loop {
                if state.stop.load(Ordering::Acquire) && queue.is_empty() {
                    return;
                }
                if let Some(item) = queue.pop_front() {
                    break Some(item);
                }
                let (guard, _) = state
                    .changed
                    .wait_timeout(queue, Duration::from_millis(500))
                    .expect("adopted queue poisoned");
                queue = guard;
            }
        };

        let Some((offset, data)) = item else {
            return;
        };
        let Some(inner) = weak.upgrade() else {
            return;
        };
        match inner.write_locked(offset, &data) {
            Ok(()) => {
                state.pending.fetch_sub(1, Ordering::AcqRel);
                state.changed.notify_all();
            }
            Err(_) => {
                /* 会话还没恢复：放回队首，等下一次唤醒重试，数据不丢。 */
                let mut queue = state.queue.lock().expect("adopted queue poisoned");
                queue.push_front((offset, data));
                drop(queue);
                thread::sleep(Duration::from_millis(500));
            }
        }
    }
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
    diagnostics: Arc<dyn MediaDiagnostics>,
}

#[derive(Default)]
struct InvalidationDispatch {
    handler: Mutex<Option<Arc<dyn Fn() + Send + Sync>>>,
    terminal_drop_recorded: AtomicBool,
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
        let cache_enabled = !read_only && cache_enabled;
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

    /* 释放前同步等待接管队列和 cache 排空。返回 false 表示在有限时间内没有
       排空；调用方记录结果，随后仍继续销毁媒体。会话已经不可用时不再等待，
       因为 worker 无法把接管记录写到远端。 */
    fn drain_for_release(&self, timeout: Duration) -> bool {
        if self.discard_pending.load(Ordering::Acquire) {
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
            return self.adopted.pending() == 0;
        }

        let deadline = Instant::now() + timeout;
        while self.adopted.pending() > 0 {
            if Instant::now() >= deadline {
                return false;
            }
            thread::sleep(Duration::from_millis(10));
        }

        match &self.path {
            Some(MediaPath::CachedRw { cache, .. }) => match cache.flush_and_wait(timeout) {
                Ok(()) => true,
                Err(error) => {
                    record_cache_failure(cache, self.diagnostics.as_ref(), &error, true, 0, 0);
                    false
                }
            },
            Some(MediaPath::Direct { .. }) | None => true,
        }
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
        let diagnostics: Arc<dyn MediaDiagnostics> = Arc::new(D::default());
        Ok(Self {
            inner: Arc::new(NetworkMediaInner::bind(
                remote_disk_id,
                session,
                metadata,
                configured_read_only,
                cache_enabled,
                cache_defaults,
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
           logical session。超时只记录，不阻塞宿主退出。 */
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

        if let MediaPath::CachedRw {
            session,
            cache,
            temp_dir,
        } = path
        {
            if self.discard_pending.load(Ordering::Acquire) {
                /* 用户已经接受丢弃：唤醒等待网络的 worker，直接销毁 cache。
                   连接仍然可用时保留逻辑 session，宿主可以在冷拔后直接重挂；
                   只有连接已经不可用时才关闭，避免 worker 永久等待。 */
                if !session.is_connection_alive() || session.ensure_usable().is_err() {
                    let _ = session.close();
                }
                drop(cache);
                let _ = fs::remove_dir_all(temp_dir);
                return;
            }

            let flushed = session.is_connection_alive()
                && session.ensure_usable().is_ok()
                && match cache.flush_and_wait(CACHE_QUIESCE_TIMEOUT) {
                    Ok(()) => true,
                    Err(error) => {
                        record_cache_failure(
                            &cache,
                            self.diagnostics.as_ref(),
                            &error,
                            true,
                            0,
                            0,
                        );
                        false
                    }
                };
            if !flushed {
                // A reconnecting session may leave cache workers waiting for a
                // new binding. Explicitly close it before dropping the cache
                // so those workers are woken instead of joining forever.
                let _ = session.close();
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

    fn fire_if_terminal(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        diagnostics: &dyn MediaDiagnostics,
    ) {
        if !is_terminal_media_error(error) {
            return;
        }
        // An auto-reconnect session can transiently surface SessionUnavailable
        // while its replacement binding is being published. Only a confirmed
        // terminal session may invalidate the mounted media.
        if session.runtime().is_some() && !session.is_terminal() {
            return;
        }
        if self
            .terminal_drop_recorded
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            diagnostics.record_terminal_drop_decision(error);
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
        let visible_len = visible_disk_backed_length(self.disk_size_bytes, offset, data.len());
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
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    buffer: &mut [u8],
) -> Result<(), BackendError> {
    if let Err(error) = session.read_at(offset, buffer) {
        diagnostics.record_network_io_failure(session, &error, false, offset, buffer.len());
        invalidation.fire_if_terminal(session, &error, diagnostics);
        return Err(map_network_error_to_backend_error(error));
    }
    Ok(())
}

fn write_session_bytes(
    session: &DiskSession,
    invalidation: &InvalidationDispatch,
    diagnostics: &dyn MediaDiagnostics,
    offset: u64,
    data: &[u8],
) -> Result<(), BackendError> {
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

fn record_cache_failure(
    cache: &Cache<DiskSessionAtIo>,
    diagnostics: &dyn MediaDiagnostics,
    error: &CacheError,
    write: bool,
    offset: u64,
    length: usize,
) {
    diagnostics.record_cache_failure(
        cache.diagnostic_handle(),
        error,
        write,
        offset,
        length,
    );
}

#[cfg(test)]
#[path = "network_media_test.rs"]
mod tests;
