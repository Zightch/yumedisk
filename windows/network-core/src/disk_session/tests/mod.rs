//! Shared harness plus data-plane tests.

mod pause;
mod reconnect;

use super::DiskSession;
use super::is_terminal_session_error;
use super::map_data_plane_error;
use crate::client::GatewayRuntime;
use crate::config::NetworkRuntimeConfig;
use crate::config::NetworkRuntimeConfigHandle;
use crate::connection_authenticator::AuthCredentials;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::hello_client::expect_client_hello;
use crate::protocol_client::ClientOperationCode;
use crate::protocol_client::FLAG_RESPONSE;
use crate::protocol_client::HEADER_SIZE;
use crate::protocol_client::MAX_DATA_PLANE_RAW_BYTES;
use crate::protocol_client::PROTOCOL_VERSION;
use crate::protocol_client::ProtocolClientError;
use crate::protocol_client::ProtocolHeader;
use crate::protocol_client::ProtocolStatusCode;
use crate::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use crate::session_describer::SessionMetadata;
use crate::transport_client::MAX_FRAME_PAYLOAD_BYTES;
use crate::transport_client::read_frame_into;
use crate::transport_client::write_frame;
use std::io::Read;
use std::net::TcpListener;
use std::sync::Arc;
use std::thread;
use std::time::Duration;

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

fn staged_connection(server_url: &str, session_id: u64) -> Arc<GatewayConnection> {
    let connection = GatewayConnection::new_test_plaintext(server_url);
    connection
        .begin_session_open()
        .expect("begin session open should succeed");
    connection
        .finish_session_open(session_id)
        .expect("finish session open should succeed");
    connection
}

fn default_runtime_config_handle() -> NetworkRuntimeConfigHandle {
    NetworkRuntimeConfigHandle::default()
}

fn read_next_request(
    stream: &mut std::net::TcpStream,
    buffer: &mut [u8],
    expected: ClientOperationCode,
) -> Vec<u8> {
    loop {
        let request = read_frame_into(stream, buffer)
            .expect("request should arrive")
            .to_vec();
        let header = crate::protocol_client::parse_request_header(&request).expect("parse request");
        if header.op_code == ClientOperationCode::ConnHeartbeat {
            let response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ConnHeartbeat,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: header.request_id,
                session_id: 0,
            }
            .encode(&[]);
            write_frame(stream, &response).expect("write heartbeat response");
            continue;
        }
        assert_eq!(header.op_code, expected);
        return request;
    }
}

fn serve_reconnect_auth(stream: &mut std::net::TcpStream, buffer: &mut [u8], auth_id: u64) {
    let auth_start = read_next_request(stream, buffer, ClientOperationCode::AuthStart);
    let auth_start_header =
        crate::protocol_client::parse_request_header(&auth_start).expect("parse auth start");
    let mut auth_start_body = Vec::new();
    auth_start_body.push(1);
    auth_start_body.extend_from_slice(&30u16.to_be_bytes());
    auth_start_body.extend_from_slice(&[7u8; 16]);
    auth_start_body.extend_from_slice(&3u16.to_be_bytes());
    auth_start_body.extend_from_slice(b"tok");
    let auth_start_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: ClientOperationCode::AuthStart,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: auth_start_header.request_id,
        session_id: 0,
    }
    .encode(&auth_start_body);
    write_frame(stream, &auth_start_response).expect("write auth start response");

    let auth_finish = read_next_request(stream, buffer, ClientOperationCode::AuthFinish);
    let auth_finish_header =
        crate::protocol_client::parse_request_header(&auth_finish).expect("parse auth finish");
    let auth_finish_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: ClientOperationCode::AuthFinish,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: auth_finish_header.request_id,
        session_id: 0,
    }
    .encode(&auth_id.to_be_bytes());
    write_frame(stream, &auth_finish_response).expect("write auth finish response");
}

fn serve_reconnect_open(
    stream: &mut std::net::TcpStream,
    buffer: &mut [u8],
    auth_id: u64,
    session_id: u64,
) {
    serve_reconnect_open_with_metadata(stream, buffer, auth_id, session_id, 4096, false);
}

fn serve_reconnect_open_with_metadata(
    stream: &mut std::net::TcpStream,
    buffer: &mut [u8],
    auth_id: u64,
    session_id: u64,
    disk_size_bytes: u64,
    read_only: bool,
) {
    serve_reconnect_auth(stream, buffer, auth_id);

    let open = read_next_request(stream, buffer, ClientOperationCode::SessionOpen);
    let open_header = crate::protocol_client::parse_request_header(&open).expect("parse open");
    let open_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionOpen,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: open_header.request_id,
        session_id,
    }
    .encode(&[]);
    write_frame(stream, &open_response).expect("write open response");

    serve_compact_handshake(stream, buffer, session_id);

    let describe = read_next_request(stream, buffer, ClientOperationCode::SessionDescribe);
    let describe_header =
        crate::protocol_client::parse_request_header(&describe).expect("parse describe");
    assert_eq!(describe_header.session_id, session_id);
    let mut describe_body = Vec::new();
    describe_body.extend_from_slice(&disk_size_bytes.to_be_bytes());
    describe_body.extend_from_slice(&u16::from(read_only).to_be_bytes());
    describe_body.extend_from_slice(&0u16.to_be_bytes());
    describe_body.extend_from_slice(&[9u8; 16]);
    let describe_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionDescribe,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: describe_header.request_id,
        session_id,
    }
    .encode(&describe_body);
    write_frame(stream, &describe_response).expect("write describe response");
}

fn serve_compact_handshake(stream: &mut std::net::TcpStream, buffer: &mut [u8], session_id: u64) {
    let renegotiate = read_next_request(stream, buffer, ClientOperationCode::CompactRenegotiate);
    let renegotiate_header =
        crate::protocol_client::parse_request_header(&renegotiate).expect("parse renegotiate");
    assert_eq!(renegotiate_header.session_id, session_id);
    let mut renegotiate_body = Vec::new();
    renegotiate_body.extend_from_slice(&1u16.to_be_bytes());
    renegotiate_body.push(2);
    renegotiate_body.push(0);
    renegotiate_body.extend_from_slice(&0u16.to_be_bytes());
    renegotiate_body.extend_from_slice(&1u16.to_be_bytes());
    let renegotiate_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: ClientOperationCode::CompactRenegotiate,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: renegotiate_header.request_id,
        session_id,
    }
    .encode(&renegotiate_body);
    write_frame(stream, &renegotiate_response).expect("write renegotiate response");

    let resume = read_next_request(stream, buffer, ClientOperationCode::SessionResume);
    let resume_header =
        crate::protocol_client::parse_request_header(&resume).expect("parse resume");
    assert_eq!(resume_header.session_id, session_id);
    let resume_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionResume,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: resume_header.request_id,
        session_id,
    }
    .encode(&[]);
    write_frame(stream, &resume_response).expect("write resume response");
}

fn serve_reconnect_open_rejected(stream: &mut std::net::TcpStream, buffer: &mut [u8]) {
    serve_reconnect_auth(stream, buffer, 2);
    let open = read_next_request(stream, buffer, ClientOperationCode::SessionOpen);
    let open_header = crate::protocol_client::parse_request_header(&open).expect("parse open");
    let open_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionOpen,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::ErrSessionOpenRejected,
        reserved: 0,
        request_id: open_header.request_id,
        session_id: 0,
    }
    .encode(&[]);
    write_frame(stream, &open_response).expect("write open reject response");
}

#[test]
fn disk_session_tracks_session_handle_and_lifecycle() {
    let connection = staged_connection("zydn://127.0.0.1:1", 77);
    let session = DiskSession::new(connection, 77, default_runtime_config_handle())
        .expect("session should build");

    assert_eq!(session.session_id(), 77);
    assert!(!session.is_closed());
}

#[test]
fn disk_session_diagnostic_snapshot_reports_terminal_state_and_contention() {
    let connection = staged_connection("zydn://127.0.0.1:1", 78);
    let session = DiskSession::new(connection, 78, default_runtime_config_handle())
        .expect("session should build");

    let initial = session.try_diagnostic_snapshot();
    assert!(initial.terminal_available);
    assert!(!initial.terminal);
    assert!(initial.session_active_available);
    assert!(initial.session_active);

    session.mark_terminal(NetworkClientError::SessionUnavailable);
    let terminal = session.try_diagnostic_snapshot();
    assert!(terminal.terminal_available);
    assert!(terminal.terminal);
    assert_eq!(terminal.terminal_error_kind, 7);

    let terminal_guard = session
        .lifecycle
        .terminal_error
        .lock()
        .expect("terminal error should not be poisoned");
    let contended = session.try_diagnostic_snapshot();
    assert!(!contended.terminal_available);
    drop(terminal_guard);
}

#[test]
fn session_unavailable_data_error_remains_reconnectable() {
    let error = map_data_plane_error(ProtocolClientError::GatewayStatus(
        ProtocolStatusCode::ErrSessionUnavailable,
    ));
    assert_eq!(error, NetworkClientError::SessionUnavailable);
    assert!(!is_terminal_session_error(&error));
}

#[test]
fn malformed_data_response_is_terminal() {
    let error = map_data_plane_error(ProtocolClientError::InvalidBody("read-response"));
    assert_eq!(
        error,
        NetworkClientError::Protocol(ProtocolClientError::InvalidBody("read-response"))
    );
    assert!(is_terminal_session_error(&error));
}

#[test]
fn disk_session_shares_closed_state_across_clones() {
    let connection = staged_connection("zydn://127.0.0.1:1", 77);
    let session = DiskSession::new(connection, 77, default_runtime_config_handle())
        .expect("session should build");
    let cloned = session.clone();

    cloned.mark_closed();

    assert!(session.is_closed());
    assert_eq!(
        session
            .ensure_usable()
            .expect_err("closed session should fail")
            .to_string(),
        "session-unavailable"
    );
}

#[test]
fn disk_session_rejects_invalid_inputs() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");

    let error = DiskSession::new(connection.clone(), 0, default_runtime_config_handle())
        .expect_err("zero session id should fail");
    assert_eq!(error.to_string(), "invalid-argument: session_id");

    let error = DiskSession::new(connection, 77, default_runtime_config_handle())
        .expect_err("inactive session should fail");
    assert_eq!(error.to_string(), "invalid-state: session_id");
}

#[test]
fn disk_session_uses_read_and_write_data_plane_requests() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let read_request = read_frame_into(&mut stream, &mut buffer)
            .expect("read request should succeed")
            .to_vec();
        let read_header = crate::protocol_client::parse_request_header(&read_request)
            .expect("parse read request");
        assert_eq!(read_header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(
            &read_request[HEADER_SIZE..HEADER_SIZE + 8],
            &8u64.to_be_bytes()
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
        .encode(&[0, b'Y', b'U', b'M', b'E']);
        write_frame(&mut stream, &read_response).expect("write read response");

        let write_request = read_frame_into(&mut stream, &mut buffer)
            .expect("write request should succeed")
            .to_vec();
        let write_header = crate::protocol_client::parse_request_header(&write_request)
            .expect("parse write request");
        assert_eq!(write_header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(
            &write_request[HEADER_SIZE..HEADER_SIZE + 8],
            &12u64.to_be_bytes()
        );
        assert_eq!(
            &write_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
            &4u32.to_be_bytes()
        );
        assert_eq!(write_request[HEADER_SIZE + 12], 0);
        assert_eq!(&write_request[HEADER_SIZE + 13..], b"DISK");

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

        let mut close_probe = [0u8; 1];
        let _ = stream.read(&mut close_probe);
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");

    let mut read_buffer = [0u8; 4];
    session
        .read_at(8, &mut read_buffer)
        .expect("read should succeed");
    assert_eq!(&read_buffer, b"YUME");

    session.write_at(12, b"DISK").expect("write should succeed");

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn disk_session_splits_large_read_requests_by_raw_limit() {
    let split_len = MAX_DATA_PLANE_RAW_BYTES as usize;
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        // 分片是并行发的，到达顺序不保证：按 offset 认领，每片各自回自己的数据。
        let mut served = 0;
        while served < 2 {
            let request = read_frame_into(&mut stream, &mut buffer)
                .expect("read request should succeed")
                .to_vec();
            let header =
                crate::protocol_client::parse_request_header(&request).expect("parse request");
            assert_eq!(header.op_code, ClientOperationCode::ReadAt);
            let offset = u64::from_be_bytes(
                request[HEADER_SIZE..HEADER_SIZE + 8]
                    .try_into()
                    .expect("offset"),
            );
            let length = u32::from_be_bytes(
                request[HEADER_SIZE + 8..HEADER_SIZE + 12]
                    .try_into()
                    .expect("length"),
            );

            let body = if offset == 0 {
                assert_eq!(length, MAX_DATA_PLANE_RAW_BYTES);
                let mut body = Vec::with_capacity(split_len + 1);
                body.push(0);
                body.extend(vec![b'A'; split_len]);
                body
            } else {
                assert_eq!(offset, u64::from(MAX_DATA_PLANE_RAW_BYTES));
                assert_eq!(length, 4);
                vec![0, b'B', b'B', b'B', b'B']
            };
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
            .encode(&body);
            write_frame(&mut stream, &response).expect("write response");
            served += 1;
        }
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");

    let mut read_buffer = vec![0u8; split_len + 4];
    session
        .read_at(0, &mut read_buffer)
        .expect("read should succeed");
    assert_eq!(&read_buffer[..split_len], vec![b'A'; split_len]);
    assert_eq!(&read_buffer[split_len..], b"BBBB");

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn disk_session_splits_large_write_requests_by_raw_limit() {
    let split_len = MAX_DATA_PLANE_RAW_BYTES as usize;
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let write_data = incompressible_test_data(split_len + 4);
    let first_chunk = write_data[..split_len].to_vec();
    let second_chunk = write_data[split_len..].to_vec();

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        // 分片是并行发的，到达顺序不保证：按 offset 认领各自的载荷。
        let mut served = 0;
        while served < 2 {
            let request = read_frame_into(&mut stream, &mut buffer)
                .expect("read request should succeed")
                .to_vec();
            let header =
                crate::protocol_client::parse_request_header(&request).expect("parse request");
            assert_eq!(header.op_code, ClientOperationCode::WriteAt);
            let offset = u64::from_be_bytes(
                request[HEADER_SIZE..HEADER_SIZE + 8]
                    .try_into()
                    .expect("offset"),
            );
            let length = u32::from_be_bytes(
                request[HEADER_SIZE + 8..HEADER_SIZE + 12]
                    .try_into()
                    .expect("length"),
            );
            assert_eq!(request[HEADER_SIZE + 12], 0);

            if offset == 8 {
                assert_eq!(length, MAX_DATA_PLANE_RAW_BYTES);
                assert_eq!(&request[HEADER_SIZE + 13..], first_chunk.as_slice());
            } else {
                assert_eq!(offset, 8 + u64::from(MAX_DATA_PLANE_RAW_BYTES));
                assert_eq!(length, 4);
                assert_eq!(&request[HEADER_SIZE + 13..], second_chunk.as_slice());
            }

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
            served += 1;
        }
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");

    session
        .write_at(8, &write_data)
        .expect("write should succeed");

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn disk_session_write_honors_runtime_config_updates() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let data = b"ABCDEFGH".repeat(1024);
    let expected = data.clone();

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let write_request = read_frame_into(&mut stream, &mut buffer)
            .expect("write request should succeed")
            .to_vec();
        let write_header = crate::protocol_client::parse_request_header(&write_request)
            .expect("parse write request");
        assert_eq!(write_header.op_code, ClientOperationCode::WriteAt);
        assert_eq!(write_request[HEADER_SIZE + 12], 0);
        assert_eq!(&write_request[HEADER_SIZE + 13..], expected.as_slice());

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

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let runtime_config = NetworkRuntimeConfigHandle::default();
    let session = DiskSession::new(connection.clone(), 77, runtime_config.clone())
        .expect("session should build");

    runtime_config.set(NetworkRuntimeConfig {
        compression_enabled: false,
    });
    session.write_at(12, &data).expect("write should succeed");

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn disk_session_returns_second_chunk_error_for_large_read() {
    let split_len = MAX_DATA_PLANE_RAW_BYTES as usize;
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        // 分片并行发出：第一片返回数据，第二片返回失败，与到达顺序无关。
        let mut served = 0;
        while served < 2 {
            // 失败分片先回来时客户端会立刻关连接，第二片请求可能永远不到；
            // 这条测试只关心客户端拿到 IoFailed，服务端读到关闭就结束。
            let request = match read_frame_into(&mut stream, &mut buffer) {
                Ok(request) => request.to_vec(),
                Err(_) => return,
            };
            let header =
                crate::protocol_client::parse_request_header(&request).expect("parse request");
            assert_eq!(header.op_code, ClientOperationCode::ReadAt);
            let offset = u64::from_be_bytes(
                request[HEADER_SIZE..HEADER_SIZE + 8]
                    .try_into()
                    .expect("offset"),
            );

            let (status_code, body) = if offset == 0 {
                let mut body = Vec::with_capacity(split_len + 1);
                body.push(0);
                body.extend(vec![b'A'; split_len]);
                (ProtocolStatusCode::Ok, body)
            } else {
                (ProtocolStatusCode::ErrIoFailed, Vec::new())
            };
            let response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ReadAt,
                flags: FLAG_RESPONSE,
                status_code,
                reserved: 0,
                request_id: header.request_id,
                session_id: header.session_id,
            }
            .encode(&body);
            // 失败分片先回来时客户端会立刻返回并关连接，另一片的响应可能写不
            // 出去；这条测试只关心客户端拿到 IoFailed。
            if write_frame(&mut stream, &response).is_err() {
                return;
            }
            served += 1;
        }
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");

    let mut read_buffer = vec![0u8; split_len + 4];
    let error = session
        .read_at(0, &mut read_buffer)
        .expect_err("second chunk failure should surface");
    assert_eq!(error, NetworkClientError::IoFailed);

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}

#[test]
fn compact_context_cache_reuses_and_rebuilds_by_version() {
    let cache = super::CompactContextCache::new();
    assert_eq!(
        cache.with_context(1, |context| context.version()).unwrap(),
        1
    );
    assert_eq!(
        cache.with_context(1, |context| context.version()).unwrap(),
        1
    );
    assert_eq!(
        cache.with_context(2, |context| context.version()).unwrap(),
        2
    );
}

#[test]
fn compact_context_pool_handles_concurrent_use_and_version_changes() {
    let cache = Arc::new(super::CompactContextCache::new());
    let mut workers = Vec::new();
    for _ in 0..8 {
        let cache = Arc::clone(&cache);
        workers.push(thread::spawn(move || {
            let input = vec![7u8; 4096];
            for _ in 0..50 {
                let encoded = cache
                    .with_context(compact::VERSION_V1, |context| context.encode(&input))
                    .expect("encode")
                    .expect("compact encode");
                let decoded = cache
                    .with_context(compact::VERSION_V1, |context| {
                        context.decode(encoded.code, &encoded.body, input.len())
                    })
                    .expect("decode")
                    .expect("compact decode");
                assert_eq!(decoded, input);
            }
        }));
    }
    for worker in workers {
        worker.join().expect("worker should finish");
    }

    // 版本切换后旧池清空，新版本仍然可用。
    let input = vec![9u8; 4096];
    let encoded = cache
        .with_context(compact::VERSION_V3, |context| context.encode(&input))
        .expect("v3 encode")
        .expect("compact encode");
    let decoded = cache
        .with_context(compact::VERSION_V3, |context| {
            context.decode(encoded.code, &encoded.body, input.len())
        })
        .expect("v3 decode")
        .expect("compact decode");
    assert_eq!(decoded, input);
}

#[test]
fn disk_session_renegotiates_compact_version_while_paused() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let pause = read_next_request(&mut stream, &mut buffer, ClientOperationCode::SessionPause);
        let pause_header =
            crate::protocol_client::parse_request_header(&pause).expect("parse pause");
        assert_eq!(pause_header.session_id, 77);
        let pause_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionPause,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: pause_header.request_id,
            session_id: 77,
        }
        .encode(&[]);
        write_frame(&mut stream, &pause_response).expect("write pause response");

        let renegotiate = read_next_request(
            &mut stream,
            &mut buffer,
            ClientOperationCode::CompactRenegotiate,
        );
        let renegotiate_header =
            crate::protocol_client::parse_request_header(&renegotiate).expect("parse renegotiate");
        assert_eq!(&renegotiate[HEADER_SIZE], &3);
        assert_eq!(
            &renegotiate[HEADER_SIZE + 1..HEADER_SIZE + 3],
            &0u16.to_be_bytes()
        );
        assert_eq!(
            &renegotiate[HEADER_SIZE + 3..HEADER_SIZE + 5],
            &1u16.to_be_bytes()
        );
        assert_eq!(
            &renegotiate[HEADER_SIZE + 5..HEADER_SIZE + 7],
            &2u16.to_be_bytes()
        );
        let mut body = Vec::new();
        body.extend_from_slice(&2u16.to_be_bytes());
        body.push(3);
        body.push(0);
        body.extend_from_slice(&0u16.to_be_bytes());
        body.extend_from_slice(&1u16.to_be_bytes());
        body.extend_from_slice(&2u16.to_be_bytes());
        let renegotiate_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::CompactRenegotiate,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: renegotiate_header.request_id,
            session_id: 77,
        }
        .encode(&body);
        write_frame(&mut stream, &renegotiate_response).expect("write renegotiate response");

        let resume =
            read_next_request(&mut stream, &mut buffer, ClientOperationCode::SessionResume);
        let resume_header =
            crate::protocol_client::parse_request_header(&resume).expect("parse resume");
        let resume_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionResume,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: resume_header.request_id,
            session_id: 77,
        }
        .encode(&[]);
        write_frame(&mut stream, &resume_response).expect("write resume response");

        // Keep the connection open until the client closes it. Dropping the
        // socket here can race the assertion that reads the compact version
        // back out of the connection lifecycle.
        while read_frame_into(&mut stream, &mut buffer).is_ok() {}
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");

    let selected = session
        .renegotiate_compact(&[0, 1, 2])
        .expect("renegotiate should succeed");
    assert_eq!(selected, 2);
    assert_eq!(connection.session_compact_version(77), Some(2));

    connection.close().expect("close should succeed");
    server.join().expect("server should join");
}
