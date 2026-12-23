use std::marker::PhantomData;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use backend_rust::BackendError;
use backend_rust::Media;
use cache::AtIo;
use cache::Cache;
use cache::CacheConfig;
use cache::CacheDiagnosticHandle;
use cache::CacheError;
use network_core::test_support::MockGateway;
use network_core::test_support::MockGatewayConfig;
use network_core::test_support::TestCodec;
use network_core::test_support::test_runtime;
use network_core::DiskSession;
use network_core::LogicalSessionId;
use network_core::NetworkClientError;
use network_core::NetworkRuntime;
use network_core::ReconnectPolicy;
use network_core::SessionCloseReason;
use network_core::SessionLifecycleState;
use network_core::SessionMetadata;
use network_core::MAX_DATA_PLANE_RAW_BYTES;

use super::CACHE_QUIESCE_TIMEOUT;
use super::DiskSessionAtIo;
use super::InvalidationDispatch;
use super::MediaDiagnostics;
use super::MediaPath;
use super::NetworkCacheDefaults;
use super::NetworkMedia;
use super::NetworkMediaInner;
use super::NoMediaDiagnostics;
use super::default_cache_config;
use super::map_network_error_to_backend_error;

const DISK_ID: &str = "ABCDEFGHIJKLMNOP";

type TestMedia = NetworkMedia<NoMediaDiagnostics>;

static DIAGNOSTIC_REGISTRATIONS: AtomicUsize = AtomicUsize::new(0);
static DIAGNOSTIC_CACHE_PROVIDERS: AtomicUsize = AtomicUsize::new(0);
static DIAGNOSTIC_NETWORK_FAILURES: AtomicUsize = AtomicUsize::new(0);
static DIAGNOSTIC_CACHE_FAILURES: AtomicUsize = AtomicUsize::new(0);
static DIAGNOSTIC_TERMINAL_DROPS: AtomicUsize = AtomicUsize::new(0);

#[derive(Default)]
struct RecordingDiagnostics;

impl MediaDiagnostics for RecordingDiagnostics {
    fn register_snapshot_providers(
        &self,
        _session: DiskSession,
        cache: Option<CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync> {
        DIAGNOSTIC_REGISTRATIONS.fetch_add(1, Ordering::SeqCst);
        if cache.is_some() {
            DIAGNOSTIC_CACHE_PROVIDERS.fetch_add(1, Ordering::SeqCst);
        }
        Box::new(())
    }

    fn record_cache_failure(
        &self,
        _cache: CacheDiagnosticHandle,
        _error: &CacheError,
        _write: bool,
        _offset: u64,
        _length: usize,
    ) {
        DIAGNOSTIC_CACHE_FAILURES.fetch_add(1, Ordering::SeqCst);
    }

    fn record_network_io_failure(
        &self,
        _session: &DiskSession,
        _error: &NetworkClientError,
        _write: bool,
        _offset: u64,
        _length: usize,
    ) {
        DIAGNOSTIC_NETWORK_FAILURES.fetch_add(1, Ordering::SeqCst);
    }

    fn record_terminal_drop_decision(&self, _error: &NetworkClientError) {
        DIAGNOSTIC_TERMINAL_DROPS.fetch_add(1, Ordering::SeqCst);
    }
}

fn reset_recording_diagnostics() {
    DIAGNOSTIC_REGISTRATIONS.store(0, Ordering::SeqCst);
    DIAGNOSTIC_CACHE_PROVIDERS.store(0, Ordering::SeqCst);
    DIAGNOSTIC_NETWORK_FAILURES.store(0, Ordering::SeqCst);
    DIAGNOSTIC_CACHE_FAILURES.store(0, Ordering::SeqCst);
    DIAGNOSTIC_TERMINAL_DROPS.store(0, Ordering::SeqCst);
}

fn start_gateway(disk_size: u64, read_only: bool) -> MockGateway {
    MockGateway::start(MockGatewayConfig::new(DISK_ID, disk_size, read_only))
        .expect("mock gateway should start")
}

fn open_session(
    gateway: &MockGateway,
    logical_id: u64,
    reconnect: ReconnectPolicy,
) -> (NetworkRuntime, DiskSession) {
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1, 2, 3]));
    let mut request = gateway.open_request(LogicalSessionId::new(logical_id), codec);
    request.reconnect = reconnect;
    let session = runtime.open_session(request).expect("session should open");
    (runtime, session)
}

fn fixed_session(gateway: &MockGateway, logical_id: u64) -> (NetworkRuntime, DiskSession) {
    open_session(gateway, logical_id, ReconnectPolicy::Disabled)
}

fn no_diagnostics() -> Arc<dyn MediaDiagnostics> {
    Arc::new(NoMediaDiagnostics)
}

fn wait_until(timeout: Duration, mut condition: impl FnMut() -> bool) {
    let deadline = Instant::now() + timeout;
    while Instant::now() < deadline {
        if condition() {
            return;
        }
        thread::sleep(Duration::from_millis(10));
    }
    assert!(condition(), "condition not met within {timeout:?}");
}

fn cache_defaults_holding_dirty_blocks() -> NetworkCacheDefaults {
    NetworkCacheDefaults {
        dirty_scan_interval: Duration::from_secs(30),
        flush_merge_ttl: Duration::from_secs(30),
        ..NetworkCacheDefaults::default()
    }
}

#[test]
fn default_cache_config_scales_4k_blocks_and_flush_defaults() {
    let config = default_cache_config(NetworkCacheDefaults::default());

    assert_eq!(config.fifo_capacity_blocks, 1536 * 8);
    assert_eq!(config.lru_capacity_blocks, 768 * 8);
    assert_eq!(config.block_size_bytes, 4 * 1024);
    // 与 cache::DEFAULT_FLUSH_IO_PARALLELISM 保持一致。
    assert_eq!(config.flush_io_parallelism, 4);
    assert_eq!(config.flush_merge_ttl, Duration::from_secs(3));
    assert_eq!(config.flush_pending_limit_bytes, 64 * 1024 * 1024);
    assert_eq!(config.flush_batch_max_bytes, 4 * 1024 * 1024);
    assert_eq!(config.readahead_bytes, 32 * 1024);
    assert_eq!(config.large_read_bypass_bytes, 64 * 1024);
    assert_eq!(config.large_write_bypass_bytes, 64 * 1024);
}

#[test]
fn bind_requires_explicit_disk_id_and_metadata() {
    let gateway = start_gateway(2048, false);
    let (runtime, session) = fixed_session(&gateway, 7);
    let metadata = session.metadata();

    let error = TestMedia::bind(
        "",
        session.clone(),
        metadata,
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect_err("bind should fail");
    assert!(matches!(error, NetworkClientError::InvalidArgument("remote_disk_id")));

    let error = TestMedia::bind(
        DISK_ID,
        session.clone(),
        SessionMetadata {
            disk_size_bytes: 0,
            ..metadata
        },
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect_err("bind should fail");
    assert!(matches!(
        error,
        NetworkClientError::InvalidArgument("disk_size_bytes")
    ));

    let _ = session.close();
    runtime.close_all();
}

#[test]
fn read_only_metadata_forces_direct_path_even_when_cache_is_requested() {
    let gateway = start_gateway(4096, true);
    let (runtime, session) = fixed_session(&gateway, 9);
    let metadata = session.metadata();

    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");

    assert!(media.read_only());
    assert!(!media.cache_enabled());
    assert_eq!(media.cache_defaults(), None);
    drop(media);
    runtime.close_all();
}

#[test]
fn read_only_cache_policy_can_enable_cached_path_for_testing() {
    let gateway = start_gateway(4096, true);
    let (runtime, session) = fixed_session(&gateway, 10);
    let metadata = session.metadata();

    let media = TestMedia::bind_with_cache_policy(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        NetworkCacheDefaults::default(),
        true,
    )
    .expect("read-only cached bind should succeed");

    assert!(media.read_only());
    assert!(media.cache_enabled());
    assert!(media.cache_defaults().is_some());
    assert_eq!(
        media
            .write_locked(0, &[1, 2, 3, 4])
            .expect_err("read-only cached media must reject writes"),
        BackendError::InvalidParameter
    );
    drop(media);
    runtime.close_all();
}

#[test]
fn read_locked_splits_large_requests_by_raw_limit_on_bypass_path() {
    let split_len = MAX_DATA_PLANE_RAW_BYTES;
    let disk_size = split_len as u64 + 4;
    let gateway = start_gateway(disk_size, true);
    let mut data = vec![b'A'; split_len];
    data.extend_from_slice(b"BBBB");
    gateway.set_data(data.clone());

    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");
    assert!(!media.cache_enabled());

    let mut buffer = vec![0u8; disk_size as usize];
    media
        .read_locked(0, &mut buffer)
        .expect("read should succeed");
    assert_eq!(&buffer[..split_len], vec![b'A'; split_len]);
    assert_eq!(&buffer[split_len..], b"BBBB");

    drop(media);
    runtime.close_all();
}

#[test]
fn write_locked_uses_direct_path_when_cache_is_disabled() {
    let gateway = start_gateway(4096, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");
    assert!(!media.read_only());
    assert!(!media.cache_enabled());
    assert_eq!(media.cache_defaults(), None);

    media
        .write_locked(4, b"WXYZ")
        .expect("direct write should succeed");
    assert_eq!(gateway.write_count(), 1);
    assert_eq!(&gateway.data()[4..8], b"WXYZ");

    drop(media);
    runtime.close_all();
}

#[test]
fn write_locked_flushes_cached_block_before_drop() {
    let block_size = NetworkCacheDefaults::default().block_size_bytes as u64;
    let gateway = start_gateway(block_size, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");
    assert!(media.cache_enabled());

    media
        .write_locked(4, b"WXYZ")
        .expect("write should be accepted into cache");
    assert!(media.cache_busy());
    assert_eq!(gateway.write_count(), 0);
    drop(media);

    assert_eq!(gateway.write_count(), 1, "cached block should flush exactly once");
    assert_eq!(&gateway.data()[4..8], b"WXYZ");
    runtime.close_all();
}

#[test]
fn drop_forces_tail_flush_before_long_scan_interval() {
    let gateway = start_gateway(100, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let invalidation = Arc::new(InvalidationDispatch::default());
    let right = DiskSessionAtIo::new(
        session.clone(),
        100,
        32,
        Arc::clone(&invalidation),
        no_diagnostics(),
    )
    .expect("adapter should build");
    let cache = Cache::new(
        CacheConfig {
            fifo_capacity_blocks: 1,
            lru_capacity_blocks: 1,
            block_size_bytes: 32,
            dirty_scan_interval: CACHE_QUIESCE_TIMEOUT + Duration::from_secs(1),
            flush_io_parallelism: 1,
            flush_merge_ttl: Duration::from_secs(3),
            flush_pending_limit_bytes: 64 * 1024,
            flush_batch_max_bytes: 16 * 1024,
            readahead_bytes: 0,
            large_read_bypass_bytes: 0,
            large_write_bypass_bytes: 0,
        },
        right,
    )
    .expect("cache should build");
    let media = NetworkMedia::<NoMediaDiagnostics> {
        inner: Arc::new(NetworkMediaInner {
            remote_disk_id: DISK_ID.to_string(),
            disk_size_bytes: 100,
            read_only: false,
            cache_enabled: true,
            invalidation,
            discard_pending: AtomicBool::new(false),
            release_drained: AtomicBool::new(false),
            adopted: super::AdoptedQueue::new(),
            sync_gate: super::SyncGate::new(),
            diagnostics: no_diagnostics(),
            _diagnostic_registrations: Box::new(()),
            path: Some(MediaPath::CachedRw { session, cache }),
        }),
        _media_diagnostics: PhantomData,
    };

    media
        .write_locked(96, &[1, 2, 3, 4])
        .expect("tail write should be accepted into cache");
    assert!(media.cache_busy());
    drop(media);

    assert_eq!(gateway.write_count(), 1, "tail block should flush exactly once");
    assert_eq!(&gateway.data()[96..100], &[1, 2, 3, 4]);
    runtime.close_all();
}

#[test]
fn adopt_pending_queues_writes_and_drains_before_release() {
    let gateway = start_gateway(4096, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");

    let mut held_metadata = metadata;
    held_metadata.read_only = true;
    gateway.set_metadata(held_metadata);

    assert_eq!(media.adopt_pending(vec![(4, b"WXYZ".to_vec())]), Ok(1));
    thread::sleep(Duration::from_millis(100));
    assert_eq!(
        media.adopted_count(),
        1,
        "adopted write must remain queued while the remote write fails"
    );
    assert_eq!(gateway.write_count(), 0);

    gateway.set_metadata(metadata);
    let started = Instant::now();
    drop(media);
    assert!(
        started.elapsed() < CACHE_QUIESCE_TIMEOUT,
        "release should wait for the adopted write and then succeed"
    );
    assert_eq!(gateway.write_count(), 1);
    assert_eq!(&gateway.data()[4..8], b"WXYZ");
    runtime.close_all();
}

#[test]
fn read_only_media_accepts_an_empty_adopt() {
    let gateway = start_gateway(4096, true);
    let (runtime, session) = fixed_session(&gateway, 29);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");
    assert!(!media.cache_enabled());

    assert_eq!(media.adopt_pending(Vec::new()), Ok(0));
    assert_eq!(media.adopted_count(), 0);
    assert_eq!(
        media.adopt_pending(vec![(0, vec![1, 2, 3, 4])]),
        Err(BackendError::InvalidParameter)
    );
    drop(media);
    runtime.close_all();
}

#[test]
fn configured_read_only_rejects_write_when_metadata_is_writable() {
    let gateway = start_gateway(4096, false);
    let (runtime, session) = fixed_session(&gateway, 19);
    let metadata = session.metadata();

    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        true,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");
    assert!(!media.cache_enabled());

    let error = media
        .write_locked(0, &[1, 2, 3, 4])
        .expect_err("write should be rejected");
    assert_eq!(error, BackendError::InvalidParameter);
    drop(media);
    runtime.close_all();
}

#[test]
fn disk_session_at_io_zero_fills_short_tail_reads() {
    let gateway = start_gateway(100, false);
    let mut initial = vec![0u8; 100];
    initial[96..100].copy_from_slice(&[9, 8, 7, 6]);
    gateway.set_data(initial);
    let (runtime, session) = fixed_session(&gateway, 77);
    let right = DiskSessionAtIo::new(
        session,
        100,
        32,
        Arc::new(InvalidationDispatch::default()),
        no_diagnostics(),
    )
    .expect("adapter should build");

    let mut buffer = [0xFFu8; 32];
    right
        .read_at(96, &mut buffer)
        .expect("tail read should succeed");
    assert_eq!(&buffer[..4], &[9, 8, 7, 6]);
    assert!(buffer[4..].iter().all(|byte| *byte == 0));

    runtime.close_all();
}

#[test]
fn disk_session_at_io_drops_bytes_past_actual_tail_on_write() {
    let gateway = start_gateway(100, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let right = DiskSessionAtIo::new(
        session,
        100,
        32,
        Arc::new(InvalidationDispatch::default()),
        no_diagnostics(),
    )
    .expect("adapter should build");

    let data = [
        1u8, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
        25, 26, 27, 28, 29, 30, 31, 32,
    ];
    right
        .write_at(96, &data)
        .expect("tail write should succeed");
    assert_eq!(gateway.write_count(), 1);
    assert_eq!(&gateway.data()[96..100], &[1, 2, 3, 4]);

    runtime.close_all();
}

#[test]
fn network_media_maps_network_failures_to_backend_errors() {
    assert_eq!(
        map_network_error_to_backend_error(NetworkClientError::SessionUnavailable),
        BackendError::SessionNotOpen
    );
    assert_eq!(
        map_network_error_to_backend_error(NetworkClientError::Transport("disconnect".to_string())),
        BackendError::SessionNotOpen
    );
    assert_eq!(
        map_network_error_to_backend_error(NetworkClientError::IoFailed),
        BackendError::InvalidParameter
    );
    assert_eq!(
        map_network_error_to_backend_error(NetworkClientError::InvalidIo("read_only")),
        BackendError::InvalidParameter
    );
}

#[test]
fn network_media_keeps_cache_defaults_per_instance() {
    let defaults_a = NetworkCacheDefaults {
        fifo_capacity_blocks: 16,
        lru_capacity_blocks: 32,
        block_size_bytes: 4096,
        dirty_scan_interval: Duration::from_millis(1500),
        flush_io_parallelism: 5,
        flush_merge_ttl: Duration::from_secs(4),
        flush_pending_limit_bytes: 24 * 1024 * 1024,
        flush_batch_max_bytes: 1024 * 1024,
        readahead_bytes: 16 * 1024,
        large_read_bypass_bytes: 32 * 1024,
        large_write_bypass_bytes: 48 * 1024,
    };
    let defaults_b = NetworkCacheDefaults {
        fifo_capacity_blocks: 4,
        lru_capacity_blocks: 12,
        block_size_bytes: 8192,
        dirty_scan_interval: Duration::from_secs(7),
        flush_io_parallelism: 2,
        flush_merge_ttl: Duration::from_secs(9),
        flush_pending_limit_bytes: 11 * 1024 * 1024,
        flush_batch_max_bytes: 512 * 1024,
        readahead_bytes: 0,
        large_read_bypass_bytes: 0,
        large_write_bypass_bytes: 0,
    };

    let gateway_a = start_gateway(4096, false);
    let (runtime_a, session_a) = fixed_session(&gateway_a, 7);
    let metadata_a = session_a.metadata();
    let media_a = TestMedia::bind(DISK_ID, session_a, metadata_a, false, true, defaults_a)
        .expect("bind should succeed");

    let gateway_b = start_gateway(4096, false);
    let (runtime_b, session_b) = fixed_session(&gateway_b, 8);
    let metadata_b = session_b.metadata();
    let media_b = TestMedia::bind(DISK_ID, session_b, metadata_b, false, true, defaults_b)
        .expect("bind should succeed");

    assert_eq!(media_a.cache_defaults(), Some(defaults_a));
    assert_eq!(media_b.cache_defaults(), Some(defaults_b));

    drop(media_a);
    drop(media_b);
    runtime_a.close_all();
    runtime_b.close_all();
}

#[test]
fn network_media_calls_invalidation_handler_on_cached_path_session_loss() {
    let gateway = start_gateway(4096, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let invalidations = Arc::new(AtomicUsize::new(0));
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed")
    .with_invalidation_handler({
        let invalidations = Arc::clone(&invalidations);
        Arc::new(move || {
            invalidations.fetch_add(1, Ordering::SeqCst);
        })
    });

    gateway.drop_connections();
    wait_until(Duration::from_secs(3), || {
        media.session().status().lifecycle == SessionLifecycleState::Terminal
    });

    let mut buffer = [0u8; 4];
    let error = media
        .read_locked(0, &mut buffer)
        .expect_err("read should fail");
    assert_eq!(error, BackendError::SessionNotOpen);
    assert_eq!(invalidations.load(Ordering::SeqCst), 1);

    media.discard_pending();
    drop(media);
    runtime.close_all();
}

#[test]
fn network_media_calls_invalidation_handler_on_session_loss() {
    let gateway = start_gateway(4096, true);
    let (runtime, session) = fixed_session(&gateway, 17);
    let metadata = session.metadata();

    let invalidations = Arc::new(AtomicUsize::new(0));
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed")
    .with_invalidation_handler({
        let invalidations = Arc::clone(&invalidations);
        Arc::new(move || {
            invalidations.fetch_add(1, Ordering::SeqCst);
        })
    });

    gateway.drop_connections();
    wait_until(Duration::from_secs(3), || {
        media.session().status().lifecycle == SessionLifecycleState::Terminal
    });

    let mut buffer = [0u8; 8];
    let error = media
        .read_locked(0, &mut buffer)
        .expect_err("read should fail");
    assert_eq!(error, BackendError::SessionNotOpen);
    assert_eq!(invalidations.load(Ordering::SeqCst), 1);

    media.discard_pending();
    drop(media);
    runtime.close_all();
}

#[test]
fn auto_reconnect_transient_session_unavailable_does_not_invalidate() {
    let gateway = start_gateway(4096, true);
    let (runtime, session) = open_session(&gateway, 17, ReconnectPolicy::Auto);
    let metadata = session.metadata();
    let invalidations = Arc::new(AtomicUsize::new(0));
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed")
    .with_invalidation_handler({
        let invalidations = Arc::clone(&invalidations);
        Arc::new(move || {
            invalidations.fetch_add(1, Ordering::SeqCst);
        })
    });

    let initial_wire = gateway.last_wire_session_id().expect("wire session id");
    gateway.set_hold_describe(true);
    gateway.drop_connections();
    wait_until(Duration::from_secs(5), || {
        media.session().status().lifecycle == SessionLifecycleState::WaitingBinding
    });
    let status = media.session().status();
    assert_eq!(status.lifecycle, SessionLifecycleState::WaitingBinding);
    assert!(!status.connection_available);
    media.inner.invalidation.fire_if_terminal(
        media.session(),
        &NetworkClientError::SessionUnavailable,
        media.inner.diagnostics.as_ref(),
    );
    assert_eq!(
        invalidations.load(Ordering::SeqCst),
        0,
        "temporary auto-reconnect SessionUnavailable must not invalidate"
    );

    wait_until(Duration::from_secs(5), || {
        gateway.last_wire_session_id() != Some(initial_wire) && gateway.describe_count() >= 2
    });
    assert_eq!(
        media.session().status().lifecycle,
        SessionLifecycleState::WaitingBinding
    );
    let wire = gateway.last_wire_session_id().expect("wire session id");
    gateway.send_close_notice(wire, SessionCloseReason::NormalClose);
    wait_until(Duration::from_secs(5), || {
        media.session().status().lifecycle == SessionLifecycleState::Terminal
    });
    media.inner.invalidation.fire_if_terminal(
        media.session(),
        &NetworkClientError::SessionUnavailable,
        media.inner.diagnostics.as_ref(),
    );
    assert_eq!(
        invalidations.load(Ordering::SeqCst),
        1,
        "confirmed terminal lifecycle must invalidate"
    );

    gateway.set_hold_describe(false);
    media.discard_pending();
    drop(media);
    runtime.close_all();
}

#[test]
fn media_diagnostics_register_providers_and_record_terminal_failure() {
    reset_recording_diagnostics();
    let gateway = start_gateway(4096, false);

    let (runtime_direct, session_direct) = fixed_session(&gateway, 31);
    let metadata_direct = session_direct.metadata();
    let direct = NetworkMedia::<RecordingDiagnostics>::bind(
        DISK_ID,
        session_direct,
        metadata_direct,
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("direct bind should succeed");
    assert_eq!(DIAGNOSTIC_REGISTRATIONS.load(Ordering::SeqCst), 1);
    assert_eq!(DIAGNOSTIC_CACHE_PROVIDERS.load(Ordering::SeqCst), 0);
    drop(direct);

    let (runtime_cached, session_cached) = fixed_session(&gateway, 32);
    let metadata_cached = session_cached.metadata();
    let cached = NetworkMedia::<RecordingDiagnostics>::bind(
        DISK_ID,
        session_cached,
        metadata_cached,
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("cached bind should succeed");
    assert_eq!(DIAGNOSTIC_REGISTRATIONS.load(Ordering::SeqCst), 2);
    assert_eq!(DIAGNOSTIC_CACHE_PROVIDERS.load(Ordering::SeqCst), 1);
    drop(cached);
    runtime_direct.close_all();
    runtime_cached.close_all();

    let gateway = start_gateway(4096, true);
    let (runtime, session) = fixed_session(&gateway, 33);
    let metadata = session.metadata();
    let media = NetworkMedia::<RecordingDiagnostics>::bind(
        DISK_ID,
        session,
        metadata,
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");
    assert_eq!(DIAGNOSTIC_REGISTRATIONS.load(Ordering::SeqCst), 3);

    gateway.drop_connections();
    wait_until(Duration::from_secs(3), || {
        media.session().status().lifecycle == SessionLifecycleState::Terminal
    });
    let mut buffer = [0u8; 4];
    let error = media
        .read_locked(0, &mut buffer)
        .expect_err("terminal read should fail");
    assert_eq!(error, BackendError::SessionNotOpen);
    assert_eq!(DIAGNOSTIC_NETWORK_FAILURES.load(Ordering::SeqCst), 1);
    assert_eq!(DIAGNOSTIC_TERMINAL_DROPS.load(Ordering::SeqCst), 1);
    assert_eq!(DIAGNOSTIC_CACHE_FAILURES.load(Ordering::SeqCst), 0);

    media.discard_pending();
    drop(media);
    runtime.close_all();
}

#[test]
fn adopted_write_bypasses_cache_on_cached_path() {
    let gateway = start_gateway(4096, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");
    assert!(media.cache_enabled());

    assert_eq!(media.adopt_pending(vec![(4, b"WXYZ".to_vec())]), Ok(1));
    wait_until(Duration::from_secs(2), || {
        gateway.write_count() >= 1 && media.adopted_count() == 0
    });
    assert_eq!(&gateway.data()[4..8], b"WXYZ");
    assert!(
        !media.cache_busy(),
        "staging records must not become cache dirty blocks"
    );

    drop(media);
    runtime.close_all();
}

#[test]
fn cache_flush_precedes_adopted_write() {
    let gateway = start_gateway(8192, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");

    media
        .write_locked(4, b"CACH")
        .expect("partial write should stay dirty in the cache");
    assert!(media.cache_busy());
    assert_eq!(media.adopt_pending(vec![(4, b"ADPT".to_vec())]), Ok(1));

    wait_until(Duration::from_secs(3), || {
        media.adopted_count() == 0 && gateway.write_count() >= 2
    });
    assert_eq!(
        &gateway.data()[4..8],
        b"ADPT",
        "cache flush must reach the remote before the adopted record"
    );
    assert!(!media.cache_busy());
    assert_eq!(gateway.write_count(), 2);

    drop(media);
    runtime.close_all();
}

#[test]
fn adopted_write_failure_preserves_queue_order_and_pending() {
    let gateway = start_gateway(4096, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");

    let mut held_metadata = metadata;
    held_metadata.read_only = true;
    gateway.set_metadata(held_metadata);

    assert_eq!(
        media.adopt_pending(vec![
            (4, b"AAAA".to_vec()),
            (4, b"BBBB".to_vec()),
        ]),
        Ok(2)
    );
    thread::sleep(Duration::from_millis(100));
    assert_eq!(
        media.adopted_count(),
        2,
        "a failed direct write must stay queued and keep the pending count"
    );
    assert_eq!(gateway.write_count(), 0);

    gateway.set_metadata(metadata);
    wait_until(Duration::from_secs(5), || {
        media.adopted_count() == 0 && gateway.write_count() == 2
    });
    assert_eq!(
        &gateway.data()[4..8],
        b"BBBB",
        "failed record should retry at the front and preserve queue order"
    );

    drop(media);
    runtime.close_all();
}

#[test]
fn discard_release_bypasses_cache_flush_and_adopted_queue() {
    let gateway = start_gateway(8192, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");

    media
        .write_locked(4, b"CACH")
        .expect("partial write should stay dirty in the cache");
    assert!(media.cache_busy());

    media.discard_pending();
    assert_eq!(media.adopt_pending(vec![(4096, b"ADPT".to_vec())]), Ok(1));
    let started = Instant::now();
    assert!(
        media
            .inner
            .drain_for_release(Duration::ZERO),
        "discard must report success immediately"
    );
    assert!(
        started.elapsed() < Duration::from_millis(200),
        "discard must not wait for cache flush or adopted writes"
    );
    assert_eq!(
        media.adopted_count(),
        1,
        "discard must not wait for the adopted queue to drain"
    );

    drop(media);
    thread::sleep(Duration::from_millis(50));
    assert_eq!(
        gateway.write_count(),
        0,
        "discard must not flush the cache or write staging records"
    );
    runtime.close_all();
}

#[test]
fn cache_flush_failure_keeps_adopted_records_queued() {
    let gateway = start_gateway(8192, false);
    let (runtime, session) = fixed_session(&gateway, 77);
    let metadata = session.metadata();
    let media = TestMedia::bind(
        DISK_ID,
        session,
        metadata,
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");

    media
        .write_locked(4, b"CACH")
        .expect("partial write should stay dirty in the cache");
    assert!(media.cache_busy());

    let mut held_metadata = metadata;
    held_metadata.read_only = true;
    gateway.set_metadata(held_metadata);
    assert_eq!(media.adopt_pending(vec![(4, b"ADPT".to_vec())]), Ok(1));
    thread::sleep(Duration::from_millis(150));
    assert_eq!(
        media.adopted_count(),
        1,
        "adopted records must stay queued when the cache flush fails"
    );
    assert_eq!(gateway.write_count(), 0);

    assert!(
        !media
            .inner
            .drain_for_release(Duration::from_millis(200)),
        "release must fail while the cache is still dirty"
    );
    assert_eq!(media.adopted_count(), 1);
    assert_eq!(&gateway.data()[4..8], &[0, 0, 0, 0]);

    gateway.set_metadata(metadata);
    wait_until(Duration::from_secs(10), || {
        media.adopted_count() == 0 && gateway.write_count() >= 2
    });
    assert_eq!(
        &gateway.data()[4..8],
        b"ADPT",
        "adopted write should follow the successful cache flush"
    );
    assert!(!media.cache_busy());

    drop(media);
    runtime.close_all();
}
