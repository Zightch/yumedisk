use std::fs;
use std::net::TcpListener;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use backend_rust::BackendError;
use backend_rust::Media;
use cache::Cache;
use cache::CacheConfig;
use cache::TempBackendKind;
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;
use network_core::client::SessionMetadata;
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
use super::default_cache_config;
use super::map_network_error_to_backend_error;

fn sample_metadata(disk_size_bytes: u64, read_only: bool) -> SessionMetadata {
    SessionMetadata {
        disk_size_bytes,
        read_only,
        backend_id: [0u8; 16],
    }
}

fn incompressible_test_data(length: usize) -> Vec<u8> {
    let mut state = 0x9E3779B97F4A7C15u64;
    let mut output = Vec::with_capacity(length);
    for _ in 0..length {
        state ^= state << 7;
        state ^= state >> 9;
        state = state.wrapping_mul(0xA24BAED4963EE407);
        output.push((state & 0xFF) as u8);
    }
    output
}

fn test_temp_dir(prefix: &str) -> PathBuf {
    let unique = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system time should be valid")
        .as_nanos();
    let path = std::env::temp_dir().join(format!("{prefix}-{unique}"));
    fs::create_dir_all(&path).expect("test temp dir should create");
    path
}

fn default_runtime_config_handle() -> network_core::config::NetworkRuntimeConfigHandle {
    network_core::config::NetworkRuntimeConfigHandle::default()
}

#[test]
fn default_cache_config_uses_memory_temp_backend() {
    let temp_dir = test_temp_dir("tauri-network-media-default-config");
    let config = default_cache_config(NetworkCacheDefaults::default(), temp_dir.clone());

    assert_eq!(config.fifo_capacity_blocks, 1536);
    assert_eq!(config.lru_capacity_blocks, 768);
    assert_eq!(config.temp_backend, TempBackendKind::Memory);
    assert_eq!(config.temp_slots, 384);
    assert_eq!(config.temp_io_parallelism, 64);
    assert_eq!(config.pre_write_slots, 768);
    assert_eq!(config.pre_write_ttl, Duration::from_secs(3));

    let _ = fs::remove_dir_all(temp_dir);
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

        let first = read_frame_into(&mut stream, &mut buffer)
            .expect("read first request should succeed")
            .to_vec();
        let first_header = parse_request_header(&first).expect("parse first");
        assert_eq!(first_header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(&first[HEADER_SIZE..HEADER_SIZE + 8], &0u64.to_be_bytes());
        assert_eq!(
            &first[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &MAX_DATA_PLANE_RAW_BYTES.to_be_bytes()
        );
        let mut first_body = Vec::with_capacity(split_len + 1);
        first_body.push(0);
        first_body.extend(vec![b'A'; split_len]);
        let first_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::ReadAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: first_header.request_id,
            session_id: first_header.session_id,
        }
        .encode(&first_body);
        write_frame(&mut stream, &first_response).expect("write first response");

        let second = read_frame_into(&mut stream, &mut buffer)
            .expect("read second request should succeed")
            .to_vec();
        let second_header = parse_request_header(&second).expect("parse second");
        assert_eq!(second_header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(
            &second[HEADER_SIZE..HEADER_SIZE + 8],
            &u64::from(MAX_DATA_PLANE_RAW_BYTES).to_be_bytes()
        );
        assert_eq!(
            &second[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &4u32.to_be_bytes()
        );
        let second_body = [0, b'B', b'B', b'B', b'B'];
        let second_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::ReadAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: second_header.request_id,
            session_id: second_header.session_id,
        }
        .encode(&second_body);
        write_frame(&mut stream, &second_response).expect("write second response");
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = NetworkMedia::bind(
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
fn write_locked_flushes_cached_block_before_drop() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let block_size = NetworkCacheDefaults::default().block_size_bytes as usize;
    let expected_first_block = incompressible_test_data(block_size);
    let expected_first_block_for_server = expected_first_block.clone();

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let read_request = read_frame_into(&mut stream, &mut buffer)
            .expect("read request should succeed")
            .to_vec();
        let read_header = parse_request_header(&read_request).expect("parse read request");
        assert_eq!(read_header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(
            &read_request[HEADER_SIZE..HEADER_SIZE + 8],
            &0u64.to_be_bytes()
        );
        assert_eq!(
            &read_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &(block_size as u32).to_be_bytes()
        );
        let mut read_body = Vec::with_capacity(block_size + 1);
        read_body.push(0);
        read_body.extend_from_slice(&expected_first_block_for_server);
        let read_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::ReadAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: read_header.request_id,
            session_id: read_header.session_id,
        }
        .encode(&read_body);
        write_frame(&mut stream, &read_response).expect("write read response");

        let write_request = read_frame_into(&mut stream, &mut buffer)
            .expect("write request should succeed")
            .to_vec();
        let write_header = parse_request_header(&write_request).expect("parse write request");
        assert_eq!(write_header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(
            &write_request[HEADER_SIZE..HEADER_SIZE + 8],
            &0u64.to_be_bytes()
        );
        assert_eq!(
            &write_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &(block_size as u32).to_be_bytes()
        );
        assert_eq!(write_request[HEADER_SIZE + 12], 0);
        let payload = &write_request[HEADER_SIZE + 13..];
        assert_eq!(payload.len(), block_size);
        assert_eq!(&payload[..4], &expected_first_block_for_server[..4]);
        assert_eq!(&payload[4..8], b"WXYZ");
        let write_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::WriteAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: write_header.request_id,
            session_id: write_header.session_id,
        }
        .encode(&[]);
        write_frame(&mut stream, &write_response).expect("write write response");
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = NetworkMedia::bind(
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
    server.join().expect("server should join");
}

#[test]
fn drop_forces_tail_flush_before_long_scan_interval() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let read_request = read_frame_into(&mut stream, &mut buffer)
            .expect("tail read request should succeed")
            .to_vec();
        let read_header = parse_request_header(&read_request).expect("parse tail read request");
        assert_eq!(read_header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(
            &read_request[HEADER_SIZE..HEADER_SIZE + 8],
            &96u64.to_be_bytes()
        );
        assert_eq!(
            &read_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &4u32.to_be_bytes()
        );
        let read_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::ReadAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: read_header.request_id,
            session_id: read_header.session_id,
        }
        .encode(&[0, 9, 8, 7, 6]);
        write_frame(&mut stream, &read_response).expect("write tail read response");

        let write_request = read_frame_into(&mut stream, &mut buffer)
            .expect("tail write request should succeed")
            .to_vec();
        let write_header = parse_request_header(&write_request).expect("parse tail write request");
        assert_eq!(write_header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(
            &write_request[HEADER_SIZE..HEADER_SIZE + 8],
            &96u64.to_be_bytes()
        );
        assert_eq!(
            &write_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &4u32.to_be_bytes()
        );
        assert_eq!(write_request[HEADER_SIZE + 12], 0);
        assert_eq!(&write_request[HEADER_SIZE + 13..], &[1, 2, 3, 4]);
        let write_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::WriteAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: write_header.request_id,
            session_id: write_header.session_id,
        }
        .encode(&[]);
        write_frame(&mut stream, &write_response).expect("write tail write response");
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let invalidation = Arc::new(InvalidationDispatch::default());
    let temp_dir = test_temp_dir("tauri-network-media-tail-drop");
    let right = DiskSessionAtIo::new(session.clone(), 100, 32, Arc::clone(&invalidation))
        .expect("adapter should build");
    let cache = Cache::new(
        CacheConfig {
            fifo_capacity_blocks: 1,
            lru_capacity_blocks: 1,
            block_size_bytes: 32,
            dirty_scan_interval: CACHE_QUIESCE_TIMEOUT + Duration::from_secs(1),
            temp_io_parallelism: 1,
            pre_write_slots: 1,
            pre_write_ttl: Duration::from_secs(3),
            temp_backend: TempBackendKind::File,
            temp_slots: 1,
            temp_dir: temp_dir.clone(),
        },
        right,
    )
    .expect("cache should build");
    let media = NetworkMedia {
        inner: Arc::new(NetworkMediaInner {
            remote_disk_id: "A1b2C3d4E5f6G7h8".to_string(),
            disk_size_bytes: 100,
            read_only: false,
            cache_enabled: true,
            invalidation,
            discard_pending: AtomicBool::new(false),
            adopted: super::AdoptedQueue::new(),
            _diagnostic_registrations: Default::default(),
            path: Some(MediaPath::CachedRw {
                session,
                cache,
                temp_dir,
            }),
        }),
    };

    media
        .write_locked(96, &[1, 2, 3, 4])
        .expect("tail write should be accepted into cache");
    drop(media);

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn read_locked_marks_media_invalid_when_session_is_terminal() {
    let connection = stage_connection("zydn://127.0.0.1:1", 17);
    let session = DiskSession::new(connection.clone(), 17, default_runtime_config_handle())
        .expect("session should build");
    clear_session(&connection, 17);

    let invalidations = Arc::new(AtomicUsize::new(0));
    let media = NetworkMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        },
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

    let mut buffer = [0u8; 8];
    let error = media
        .read_locked(0, &mut buffer)
        .expect_err("read should fail");
    assert_eq!(error, BackendError::SessionNotOpen);
    assert_eq!(invalidations.load(Ordering::SeqCst), 1);
}

#[test]
fn configured_read_only_rejects_write_when_metadata_is_writable() {
    let connection = stage_connection("zydn://127.0.0.1:2", 19);
    let session = DiskSession::new(connection, 19, default_runtime_config_handle())
        .expect("session should build");

    let media = NetworkMedia::bind(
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
fn read_only_media_accepts_an_empty_adopt() {
    let connection = stage_connection("zydn://127.0.0.1:4", 29);
    let session = DiskSession::new(connection, 29, default_runtime_config_handle())
        .expect("session should build");
    let media = NetworkMedia::bind(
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
fn writable_media_bypasses_cache_when_cache_option_is_off() {
    let connection = stage_connection("zydn://127.0.0.1:3", 23);
    let session = DiskSession::new(connection, 23, default_runtime_config_handle())
        .expect("session should build");

    let media = NetworkMedia::bind(
        "Q1w2E3r4T5y6U7i8",
        session,
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        },
        false,
        false,
        NetworkCacheDefaults::default(),
    )
    .expect("bind should succeed");

    assert!(!media.cache_enabled());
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
