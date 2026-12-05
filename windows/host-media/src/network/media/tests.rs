use std::marker::PhantomData;
use std::net::TcpListener;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::sync::Mutex;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use backend_rust::BackendError;
use backend_rust::Media;
use cache::AtIo;
use cache::Cache;
use cache::CacheConfig;
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;
use network_core::client::SessionMetadata;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::protocol::ClientOperationCode;
use network_core::protocol::FLAG_RESPONSE;
use network_core::protocol::HEADER_SIZE;
use network_core::protocol::MAX_DATA_PLANE_RAW_BYTES;
use network_core::protocol::PROTOCOL_VERSION;
use network_core::protocol::ProtocolHeader;
use network_core::protocol::ProtocolStatusCode;
use network_core::protocol::parse_request_header;
use network_core::test_support::clear_session;
use network_core::test_support::expect_client_hello;
use network_core::test_support::stage_connection;
use network_core::transport::MAX_FRAME_PAYLOAD_BYTES;
use network_core::transport::read_frame_into;
use network_core::transport::write_frame;

use super::CACHE_QUIESCE_TIMEOUT;
use super::DiskSessionAtIo;
use super::InvalidationDispatch;
use super::MediaPath;
use super::NetworkCacheDefaults;
use super::NetworkMedia;
use super::NetworkMediaInner;
use super::NoMediaDiagnostics;
use super::default_cache_config;
use super::map_network_error_to_backend_error;

type TestMedia = NetworkMedia<NoMediaDiagnostics>;

fn sample_metadata(disk_size_bytes: u64, read_only: bool) -> SessionMetadata {
    SessionMetadata {
        disk_size_bytes,
        read_only,
        backend_id: [0u8; 16],
    }
}

fn default_runtime_config_handle() -> NetworkRuntimeConfigHandle {
    NetworkRuntimeConfigHandle::default()
}

fn no_diagnostics() -> Arc<dyn super::MediaDiagnostics> {
    Arc::new(NoMediaDiagnostics)
}

/* 分片请求可以并行到达，服务端按 offset 认领而不是按到达顺序。 */
fn read_next_data_request(
    stream: &mut std::net::TcpStream,
    buffer: &mut [u8],
) -> Option<(ProtocolHeader, Vec<u8>)> {
    loop {
        let request = read_frame_into(stream, buffer).ok()?.to_vec();
        let header = parse_request_header(&request).expect("parse request");
        if header.op_code == ClientOperationCode::ConnHeartbeat {
            write_ok_response(stream, &header, &[]);
            continue;
        }
        return Some((header, request));
    }
}

fn write_ok_response(stream: &mut std::net::TcpStream, request: &ProtocolHeader, body: &[u8]) {
    write_status_response(stream, request, ProtocolStatusCode::Ok, body);
}

fn write_status_response(
    stream: &mut std::net::TcpStream,
    request: &ProtocolHeader,
    status_code: ProtocolStatusCode,
    body: &[u8],
) {
    let response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: request.op_code,
        flags: FLAG_RESPONSE,
        status_code,
        reserved: 0,
        request_id: request.request_id,
        session_id: request.session_id,
    }
    .encode(body);
    write_frame(stream, &response).expect("write response");
}

fn write_zero_filled_read_response(
    stream: &mut std::net::TcpStream,
    request: &ProtocolHeader,
    length: usize,
) {
    let body = vec![0u8; length + 1];
    write_ok_response(stream, request, &body);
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

fn request_offset(request: &[u8]) -> u64 {
    u64::from_be_bytes(
        request[HEADER_SIZE..HEADER_SIZE + 8]
            .try_into()
            .expect("offset bytes"),
    )
}

fn request_length(request: &[u8]) -> usize {
    u32::from_be_bytes(
        request[HEADER_SIZE + 8..HEADER_SIZE + 12]
            .try_into()
            .expect("length bytes"),
    ) as usize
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
    let connection = stage_connection("zydn://127.0.0.1:9000", 7);
    let session = DiskSession::new(connection, 7, default_runtime_config_handle())
        .expect("session should build");

    let error = TestMedia::bind(
        "",
        session,
        sample_metadata(2048, false),
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect_err("bind should fail");
    assert_eq!(error.to_string(), "invalid-argument: remote_disk_id");
}

#[test]
fn read_only_metadata_forces_direct_path_even_when_cache_is_requested() {
    let session = DiskSession::new(
        stage_connection("zydn://127.0.0.1:9002", 9),
        9,
        default_runtime_config_handle(),
    )
    .expect("session should build");

    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, true),
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");

    assert!(media.read_only());
    assert!(!media.cache_enabled());
    assert_eq!(media.cache_defaults(), None);
}

#[test]
fn read_only_cache_policy_can_enable_cached_path_for_testing() {
    let session = DiskSession::new(
        stage_connection("zydn://127.0.0.1:9003", 10),
        10,
        default_runtime_config_handle(),
    )
    .expect("session should build");

    let media = TestMedia::bind_with_cache_policy(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, true),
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
}

#[test]
fn read_locked_splits_large_requests_by_raw_limit_on_bypass_path() {
    let split_len = MAX_DATA_PLANE_RAW_BYTES as usize;
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let mut seen = Vec::new();

        while seen.len() < 2 {
            let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) else {
                panic!("client closed before both split requests arrived");
            };
            assert_eq!(header.op_code, ClientOperationCode::ReadAt);
            let offset = request_offset(&request);
            let length = request_length(&request);
            let body = match offset {
                0 => {
                    assert_eq!(length, split_len);
                    seen.push(0u8);
                    let mut body = Vec::with_capacity(split_len + 1);
                    body.push(0);
                    body.extend(vec![b'A'; split_len]);
                    body
                }
                value if value == MAX_DATA_PLANE_RAW_BYTES as u64 => {
                    assert_eq!(length, 4);
                    seen.push(1u8);
                    vec![0, b'B', b'B', b'B', b'B']
                }
                other => panic!("unexpected split offset {other}"),
            };
            write_ok_response(&mut stream, &header, &body);
        }
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(u64::from(MAX_DATA_PLANE_RAW_BYTES) + 4, true),
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");
    assert!(!media.cache_enabled());

    let mut buffer = vec![0u8; split_len + 4];
    media
        .read_locked(0, &mut buffer)
        .expect("read should succeed");
    assert_eq!(&buffer[..split_len], vec![b'A'; split_len]);
    assert_eq!(&buffer[split_len..], b"BBBB");

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn write_locked_uses_direct_path_when_cache_is_disabled() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) else {
            panic!("write request should arrive");
        };
        assert_eq!(header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(request_offset(&request), 4);
        assert_eq!(request_length(&request), 4);
        assert_eq!(request[HEADER_SIZE + 12], 0);
        assert_eq!(&request[HEADER_SIZE + 13..], b"WXYZ");
        write_ok_response(&mut stream, &header, &[]);
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, false),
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

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn write_locked_flushes_cached_block_before_drop() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let block_size = NetworkCacheDefaults::default().block_size_bytes as usize;

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let mut writes = 0usize;
        while let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) {
            let offset = request_offset(&request);
            let length = request_length(&request);
            let body = match header.op_code {
                ClientOperationCode::WriteAt => {
                    writes += 1;
                    assert_eq!(offset, 4);
                    assert_eq!(length, 4);
                    assert_eq!(request[HEADER_SIZE + 12], 0);
                    assert_eq!(&request[HEADER_SIZE + 13..], b"WXYZ");
                    Vec::new()
                }
                other => panic!("unexpected request {other:?}"),
            };
            write_ok_response(&mut stream, &header, &body);
        }
        writes
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(block_size as u64, false),
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");
    assert!(media.cache_enabled());

    media
        .write_locked(4, b"WXYZ")
        .expect("write should be accepted into cache");
    assert!(media.cache_busy());
    drop(media);

    connection.close().expect("close should succeed");
    let writes = server.join().expect("server should join");
    assert_eq!(writes, 1, "cached block should flush exactly once");
}

#[test]
fn drop_forces_tail_flush_before_long_scan_interval() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let mut writes = 0usize;
        while let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) {
            let offset = request_offset(&request);
            let length = request_length(&request);
            let body = match header.op_code {
                ClientOperationCode::WriteAt => {
                    writes += 1;
                    assert_eq!(offset, 96);
                    assert_eq!(length, 4);
                    assert_eq!(request[HEADER_SIZE + 12], 0);
                    assert_eq!(&request[HEADER_SIZE + 13..], &[1, 2, 3, 4]);
                    Vec::new()
                }
                other => panic!("unexpected request {other:?}"),
            };
            write_ok_response(&mut stream, &header, &body);
        }
        writes
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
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
            remote_disk_id: "A1b2C3d4E5f6G7h8".to_string(),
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
    drop(media);

    connection.close().expect("close should succeed");
    let writes = server.join().expect("server should join");
    assert_eq!(writes, 1, "tail block should flush exactly once");
}

#[test]
fn adopt_pending_queues_writes_and_drains_before_release() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) else {
            panic!("adopted write should arrive");
        };
        assert_eq!(header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(request_offset(&request), 4);
        assert_eq!(request_length(&request), 4);
        assert_eq!(&request[HEADER_SIZE + 13..], b"WXYZ");
        /* 保持写请求未完成，证明 adopt_pending 在写回前就返回了。 */
        thread::sleep(Duration::from_millis(200));
        write_ok_response(&mut stream, &header, &[]);
        while read_frame_into(&mut stream, &mut buffer).is_ok() {}
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, false),
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");

    assert_eq!(media.adopt_pending(vec![(4, b"WXYZ".to_vec())]), Ok(1));
    assert_eq!(
        media.adopted_count(),
        1,
        "adopt_pending returned while the write was still in the queue"
    );

    let started = Instant::now();
    drop(media);
    assert!(
        started.elapsed() >= Duration::from_millis(100),
        "release should wait for the adopted write"
    );

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn read_only_media_accepts_an_empty_adopt() {
    let connection = stage_connection("zydn://127.0.0.1:4", 29);
    let session = DiskSession::new(connection, 29, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "R3a4B5c6D7e8F9g0",
        session,
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: true,
            backend_id: [0; 16],
        },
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
}

#[test]
fn configured_read_only_rejects_write_when_metadata_is_writable() {
    let connection = stage_connection("zydn://127.0.0.1:2", 19);
    let session = DiskSession::new(connection, 19, default_runtime_config_handle())
        .expect("session should build");

    let media = TestMedia::bind(
        "Z9y8X7w6V5u4T3s2",
        session,
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        },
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
}

#[test]
fn disk_session_at_io_zero_fills_short_tail_reads() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) else {
            panic!("read request should arrive");
        };
        assert_eq!(header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(request_offset(&request), 96);
        assert_eq!(request_length(&request), 4);
        write_ok_response(&mut stream, &header, &[0, 9, 8, 7, 6]);
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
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

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn disk_session_at_io_drops_bytes_past_actual_tail_on_write() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) else {
            panic!("write request should arrive");
        };
        assert_eq!(header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(request_offset(&request), 96);
        assert_eq!(request_length(&request), 4);
        assert_eq!(request[HEADER_SIZE + 12], 0);
        assert_eq!(&request[HEADER_SIZE + 13..], &[1, 2, 3, 4]);
        write_ok_response(&mut stream, &header, &[]);
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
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

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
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

    let session_a = DiskSession::new(
        stage_connection("zydn://127.0.0.1:9000", 7),
        7,
        default_runtime_config_handle(),
    )
    .expect("session should build");
    let media_a = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session_a,
        sample_metadata(4096, false),
        false,
        true,
        defaults_a,
    )
    .expect("bind should succeed");

    let session_b = DiskSession::new(
        stage_connection("zydn://127.0.0.1:9001", 8),
        8,
        default_runtime_config_handle(),
    )
    .expect("session should build");
    let media_b = TestMedia::bind(
        "H8g7F6e5D4c3B2a1",
        session_b,
        sample_metadata(4096, false),
        false,
        true,
        defaults_b,
    )
    .expect("bind should succeed");

    assert_eq!(media_a.cache_defaults(), Some(defaults_a));
    assert_eq!(media_b.cache_defaults(), Some(defaults_b));
}

#[test]
fn network_media_calls_invalidation_handler_on_cached_path_session_loss() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let Some((header, _request)) = read_next_data_request(&mut stream, &mut buffer) else {
            panic!("read request should arrive");
        };
        assert_eq!(header.op_code, ClientOperationCode::ReadAt);
        let response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::ReadAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::ErrSessionUnavailable,
            reserved: 0,
            request_id: header.request_id,
            session_id: header.session_id,
        }
        .encode(&[]);
        write_frame(&mut stream, &response).expect("write response");
        thread::sleep(Duration::from_millis(20));
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let (invalidate_tx, invalidate_rx) = mpsc::channel();
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, false),
        false,
        true,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed")
    .with_invalidation_handler(Arc::new(move || {
        let _ = invalidate_tx.send(());
    }));

    let mut buffer = [0u8; 4];
    let error = media
        .read_locked(0, &mut buffer)
        .expect_err("read should fail");
    assert_eq!(error, BackendError::SessionNotOpen);
    invalidate_rx
        .recv_timeout(Duration::from_millis(200))
        .expect("invalidation handler should fire");

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn network_media_calls_invalidation_handler_on_session_loss() {
    let connection = stage_connection("zydn://127.0.0.1:1", 17);
    let session = DiskSession::new(connection.clone(), 17, default_runtime_config_handle())
        .expect("session should build");
    clear_session(&connection, 17);

    let invalidations = Arc::new(AtomicUsize::new(0));
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, true),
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

    let mut buffer = [0u8; 8];
    let error = media
        .read_locked(0, &mut buffer)
        .expect_err("read should fail");
    assert_eq!(error, BackendError::SessionNotOpen);
    assert_eq!(invalidations.load(Ordering::SeqCst), 1);
}

fn cache_defaults_holding_dirty_blocks() -> NetworkCacheDefaults {
    NetworkCacheDefaults {
        dirty_scan_interval: Duration::from_secs(30),
        flush_merge_ttl: Duration::from_secs(30),
        ..NetworkCacheDefaults::default()
    }
}

#[test]
fn adopted_write_bypasses_cache_on_cached_path() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let (written_tx, written_rx) = mpsc::channel();

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        while let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) {
            assert_eq!(header.op_code, ClientOperationCode::WriteAt);
            assert_eq!(request_offset(&request), 4);
            assert_eq!(request_length(&request), 4);
            assert_eq!(&request[HEADER_SIZE + 13..], b"WXYZ");
            write_ok_response(&mut stream, &header, &[]);
            let _ = written_tx.send(());
        }
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, false),
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");
    assert!(media.cache_enabled());

    assert_eq!(media.adopt_pending(vec![(4, b"WXYZ".to_vec())]), Ok(1));
    written_rx
        .recv_timeout(Duration::from_secs(1))
        .expect("adopted write should reach the remote directly instead of entering the cache");
    wait_until(Duration::from_secs(1), || media.adopted_count() == 0);
    assert!(
        !media.cache_busy(),
        "staging records must not become cache dirty blocks"
    );

    drop(media);
    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn cache_flush_precedes_adopted_write() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let (order_tx, order_rx) = mpsc::channel();

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        while let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) {
            match header.op_code {
                ClientOperationCode::ReadAt => {
                    write_zero_filled_read_response(
                        &mut stream,
                        &header,
                        request_length(&request),
                    );
                }
                ClientOperationCode::WriteAt => {
                    write_ok_response(&mut stream, &header, &[]);
                    let _ = order_tx.send(request_offset(&request));
                }
                other => panic!("unexpected request {other:?}"),
            }
        }
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(8192, false),
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");

    media
        .write_locked(4, b"CACH")
        .expect("partial write should stay dirty in the cache");
    assert!(media.cache_busy());
    assert_eq!(
        media.adopt_pending(vec![(4096, b"ADPT".to_vec())]),
        Ok(1)
    );

    assert_eq!(
        order_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("cache dirty block should flush first"),
        4
    );
    assert_eq!(
        order_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("adopted record should follow the cache flush"),
        4096
    );
    wait_until(Duration::from_secs(1), || media.adopted_count() == 0);
    assert!(!media.cache_busy());

    drop(media);
    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn adopted_write_failure_preserves_queue_order_and_pending() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let (attempt_tx, attempt_rx) = mpsc::channel();
    let (written_tx, written_rx) = mpsc::channel();

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let mut fail_first = true;
        while let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) {
            assert_eq!(header.op_code, ClientOperationCode::WriteAt);
            let offset = request_offset(&request);
            if offset == 4 && fail_first {
                fail_first = false;
                write_status_response(
                    &mut stream,
                    &header,
                    ProtocolStatusCode::ErrIoFailed,
                    &[],
                );
                let _ = attempt_tx.send(offset);
                continue;
            }
            write_ok_response(&mut stream, &header, &[]);
            let _ = written_tx.send(offset);
        }
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, false),
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");

    assert_eq!(
        media.adopt_pending(vec![
            (4, b"AAAA".to_vec()),
            (8, b"BBBB".to_vec()),
        ]),
        Ok(2)
    );
    assert_eq!(
        attempt_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("first adopted write should be attempted"),
        4
    );
    assert_eq!(
        media.adopted_count(),
        2,
        "a failed direct write must stay queued and keep the pending count"
    );

    assert_eq!(
        written_rx
            .recv_timeout(Duration::from_secs(3))
            .expect("failed record should be retried at the front"),
        4
    );
    assert_eq!(
        written_rx
            .recv_timeout(Duration::from_secs(3))
            .expect("second record should follow in queue order"),
        8
    );
    wait_until(Duration::from_secs(1), || media.adopted_count() == 0);

    drop(media);
    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn discard_release_bypasses_cache_flush_and_adopted_queue() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let writes = Arc::new(AtomicUsize::new(0));

    let server = thread::spawn({
        let writes = Arc::clone(&writes);
        move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            while let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) {
                match header.op_code {
                    ClientOperationCode::ReadAt => {
                        write_zero_filled_read_response(
                            &mut stream,
                            &header,
                            request_length(&request),
                        );
                    }
                    ClientOperationCode::WriteAt => {
                        writes.fetch_add(1, Ordering::SeqCst);
                        write_ok_response(&mut stream, &header, &[]);
                    }
                    other => panic!("unexpected request {other:?}"),
                }
            }
        }
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(8192, false),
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
    assert_eq!(
        media.adopt_pending(vec![(4096, b"ADPT".to_vec())]),
        Ok(1)
    );
    let started = Instant::now();
    assert!(
        media
            .inner
            .drain_for_release(Duration::from_millis(0)),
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
    connection.close().expect("close should succeed");
    server.join().expect("server should join");
    assert_eq!(
        writes.load(Ordering::SeqCst),
        0,
        "discard must not flush the cache or write staging records"
    );
}

#[test]
fn cache_flush_failure_keeps_adopted_records_queued() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let fail = Arc::new(AtomicBool::new(false));
    let attempts = Arc::new(Mutex::new(Vec::new()));

    let server = thread::spawn({
        let fail = Arc::clone(&fail);
        let attempts = Arc::clone(&attempts);
        move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            while let Some((header, request)) = read_next_data_request(&mut stream, &mut buffer) {
                match header.op_code {
                    ClientOperationCode::ReadAt => {
                        write_zero_filled_read_response(
                            &mut stream,
                            &header,
                            request_length(&request),
                        );
                    }
                    ClientOperationCode::WriteAt => {
                        let offset = request_offset(&request);
                        attempts.lock().expect("attempts poisoned").push(offset);
                        if fail.load(Ordering::SeqCst) {
                            write_status_response(
                                &mut stream,
                                &header,
                                ProtocolStatusCode::ErrIoFailed,
                                &[],
                            );
                        } else {
                            write_ok_response(&mut stream, &header, &[]);
                        }
                    }
                    other => panic!("unexpected request {other:?}"),
                }
            }
        }
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = TestMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(8192, false),
        false,
        true,
        cache_defaults_holding_dirty_blocks(),
    )
    .expect("bind should succeed");

    media
        .write_locked(4, b"CACH")
        .expect("partial write should stay dirty in the cache");
    assert!(media.cache_busy());

    fail.store(true, Ordering::SeqCst);
    assert_eq!(
        media.adopt_pending(vec![(4100, b"ADPT".to_vec())]),
        Ok(1)
    );
    wait_until(Duration::from_secs(1), || {
        !attempts.lock().expect("attempts poisoned").is_empty()
    });

    assert!(
        !media
            .inner
            .drain_for_release(Duration::from_millis(150)),
        "release must fail while the cache is still dirty"
    );
    assert_eq!(
        media.adopted_count(),
        1,
        "adopted records must stay queued when the cache flush fails"
    );
    assert!(
        attempts
            .lock()
            .expect("attempts poisoned")
            .iter()
            .all(|offset| *offset == 4),
        "staging must not be written before the cache is clean"
    );

    fail.store(false, Ordering::SeqCst);
    wait_until(Duration::from_secs(5), || media.adopted_count() == 0);

    let attempts = attempts.lock().expect("attempts poisoned").clone();
    assert_eq!(
        attempts.last().copied(),
        Some(4100),
        "adopted write should follow the successful cache flush"
    );
    assert!(
        attempts[..attempts.len() - 1]
            .iter()
            .all(|offset| *offset == 4),
        "no staging write may precede the cache flush"
    );
    assert!(!media.cache_busy());

    drop(media);
    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}
