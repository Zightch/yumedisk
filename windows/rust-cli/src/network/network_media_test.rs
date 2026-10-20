use super::CACHE_QUIESCE_TIMEOUT;
use super::DiskSessionAtIo;
use super::NetworkCacheDefaults;
use super::NetworkMedia;
use super::map_network_error_to_backend_error;
use backend_rust::BackendError;
use backend_rust::Media;
use cache::AtIo;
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
use std::net::TcpListener;
use std::sync::Arc;
use std::sync::mpsc;
use std::thread;
use std::time::Duration;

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

fn default_cache_defaults() -> NetworkCacheDefaults {
    NetworkCacheDefaults::default()
}

fn default_runtime_config_handle() -> NetworkRuntimeConfigHandle {
    NetworkRuntimeConfigHandle::default()
}

#[test]
fn bind_requires_explicit_disk_id_and_metadata() {
    let connection = stage_connection("zydn://127.0.0.1:9000", 7);
    let session = DiskSession::new(connection, 7, default_runtime_config_handle())
        .expect("session should build");

    let error = NetworkMedia::bind(
        "",
        session,
        sample_metadata(2048, false),
        true,
        default_cache_defaults(),
    )
    .expect_err("bind should fail");
    assert_eq!(error.to_string(), "invalid-argument: disk_id");
}

#[test]
fn read_only_metadata_forces_direct_path_even_when_cache_is_requested() {
    let session = DiskSession::new(
        stage_connection("zydn://127.0.0.1:9002", 9),
        9,
        default_runtime_config_handle(),
    )
    .expect("session should build");

    let media = NetworkMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, true),
        true,
        default_cache_defaults(),
    )
    .expect("bind should succeed");

    assert!(media.read_only());
    assert!(!media.cache_enabled());
    assert_eq!(media.cache_defaults(), None);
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
        true,
        default_cache_defaults(),
    )
    .expect("bind should succeed");
    assert_eq!(media.disk_id(), "A1b2C3d4E5f6G7h8");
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

        let write_request = read_frame_into(&mut stream, &mut buffer)
            .expect("write request should succeed")
            .to_vec();
        let write_header = parse_request_header(&write_request).expect("parse write request");
        assert_eq!(write_header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(
            &write_request[HEADER_SIZE..HEADER_SIZE + 8],
            &4u64.to_be_bytes()
        );
        assert_eq!(
            &write_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &4u32.to_be_bytes()
        );
        assert_eq!(write_request[HEADER_SIZE + 12], 0);
        assert_eq!(&write_request[HEADER_SIZE + 13..], b"WXYZ");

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
        write_frame(&mut stream, &write_response).expect("write response");
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let media = NetworkMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, false),
        false,
        default_cache_defaults(),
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
    let block_size = 32 * 1024usize;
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
        true,
        default_cache_defaults(),
    )
    .expect("bind should succeed");

    media
        .write_locked(4, b"WXYZ")
        .expect("write should be accepted into cache");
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
    let media = NetworkMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(100, false),
        true,
        NetworkCacheDefaults {
            fifo_capacity_blocks: 1,
            lru_capacity_blocks: 1,
            block_size_bytes: 32,
            dirty_scan_interval: CACHE_QUIESCE_TIMEOUT + Duration::from_secs(1),
            temp_io_parallelism: 1,
            temp_slots: 1,
            pre_write_slots: 1,
            pre_write_ttl: Duration::from_secs(3),
        },
    )
    .expect("bind should succeed");

    media
        .write_locked(96, &[1, 2, 3, 4])
        .expect("tail write should be accepted into cache");
    drop(media);

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn disk_session_at_io_zero_fills_short_tail_reads() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let read_request = read_frame_into(&mut stream, &mut buffer)
            .expect("read request should succeed")
            .to_vec();
        let header = parse_request_header(&read_request).expect("parse request");
        assert_eq!(header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(
            &read_request[HEADER_SIZE..HEADER_SIZE + 8],
            &96u64.to_be_bytes()
        );
        assert_eq!(
            &read_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &4u32.to_be_bytes()
        );

        let response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::ReadAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: header.request_id,
            session_id: header.session_id,
        }
        .encode(&[0, 9, 8, 7, 6]);
        write_frame(&mut stream, &response).expect("write response");
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let right = DiskSessionAtIo::new(
        session,
        100,
        32,
        Arc::new(super::InvalidationDispatch::default()),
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

        let write_request = read_frame_into(&mut stream, &mut buffer)
            .expect("write request should succeed")
            .to_vec();
        let header = parse_request_header(&write_request).expect("parse write request");
        assert_eq!(header.op_code, ClientOperationCode::WriteAt);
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

        let response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::WriteAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: header.request_id,
            session_id: header.session_id,
        }
        .encode(&[]);
        write_frame(&mut stream, &response).expect("write response");
    });

    let connection = stage_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");
    let right = DiskSessionAtIo::new(
        session,
        100,
        32,
        Arc::new(super::InvalidationDispatch::default()),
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
        block_size_bytes: 48 * 1024,
        dirty_scan_interval: Duration::from_millis(1500),
        temp_io_parallelism: 5,
        temp_slots: 8,
        pre_write_slots: 24,
        pre_write_ttl: Duration::from_secs(4),
    };
    let defaults_b = NetworkCacheDefaults {
        fifo_capacity_blocks: 4,
        lru_capacity_blocks: 12,
        block_size_bytes: 96 * 1024,
        dirty_scan_interval: Duration::from_secs(7),
        temp_io_parallelism: 2,
        temp_slots: 3,
        pre_write_slots: 11,
        pre_write_ttl: Duration::from_secs(9),
    };

    let session_a = DiskSession::new(
        stage_connection("zydn://127.0.0.1:9000", 7),
        7,
        default_runtime_config_handle(),
    )
    .expect("session should build");
    let media_a = NetworkMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session_a,
        sample_metadata(4096, false),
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
    let media_b = NetworkMedia::bind(
        "H8g7F6e5D4c3B2a1",
        session_b,
        sample_metadata(4096, false),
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
        let request = read_frame_into(&mut stream, &mut buffer)
            .expect("read request should succeed")
            .to_vec();
        let header = parse_request_header(&request).expect("parse request");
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
    let media = NetworkMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, false),
        true,
        default_cache_defaults(),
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

    let invalidations = Arc::new(std::sync::atomic::AtomicUsize::new(0));
    let media = NetworkMedia::bind(
        "A1b2C3d4E5f6G7h8",
        session,
        sample_metadata(4096, true),
        true,
        default_cache_defaults(),
    )
    .expect("bind should succeed")
    .with_invalidation_handler({
        let invalidations = Arc::clone(&invalidations);
        Arc::new(move || {
            invalidations.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
        })
    });

    let mut buffer = [0u8; 8];
    let error = media
        .read_locked(0, &mut buffer)
        .expect_err("read should fail");
    assert_eq!(error, BackendError::SessionNotOpen);
    assert_eq!(invalidations.load(std::sync::atomic::Ordering::SeqCst), 1);
}
