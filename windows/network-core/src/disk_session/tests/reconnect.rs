//! Reconnect and lifecycle tests.

use super::*;

#[test]
fn reconnecting_disk_session_reauthenticates_and_retries_pending_read() {
    let claim_code =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener
        .local_addr()
        .expect("local address should be available");
    let server = thread::spawn(move || {
        let (mut first, _) = listener.accept().expect("initial connection should arrive");
        expect_client_hello(&mut first);
        thread::sleep(Duration::from_millis(25));
        drop(first);

        let (mut stream, _) = listener.accept().expect("reconnect should arrive");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let auth_start =
            read_next_request(&mut stream, &mut buffer, ClientOperationCode::AuthStart);
        let auth_start_header =
            crate::protocol_client::parse_request_header(&auth_start).expect("parse auth start");
        assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);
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
        write_frame(&mut stream, &auth_start_response).expect("write auth start response");

        let auth_finish =
            read_next_request(&mut stream, &mut buffer, ClientOperationCode::AuthFinish);
        let auth_finish_header =
            crate::protocol_client::parse_request_header(&auth_finish).expect("parse auth finish");
        assert_eq!(auth_finish_header.op_code, ClientOperationCode::AuthFinish);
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
        .encode(&2u64.to_be_bytes());
        write_frame(&mut stream, &auth_finish_response).expect("write auth finish response");

        let open = read_next_request(&mut stream, &mut buffer, ClientOperationCode::SessionOpen);
        let open_header = crate::protocol_client::parse_request_header(&open).expect("parse open");
        assert_eq!(open_header.op_code, ClientOperationCode::SessionOpen);
        let open_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionOpen,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: open_header.request_id,
            session_id: 88,
        }
        .encode(&[]);
        write_frame(&mut stream, &open_response).expect("write open response");
        super::serve_compact_handshake(&mut stream, &mut buffer, 88);

        let describe = read_next_request(
            &mut stream,
            &mut buffer,
            ClientOperationCode::SessionDescribe,
        );
        let describe_header =
            crate::protocol_client::parse_request_header(&describe).expect("parse describe");
        assert_eq!(
            describe_header.op_code,
            ClientOperationCode::SessionDescribe
        );
        assert_eq!(describe_header.session_id, 88);
        let mut describe_body = Vec::new();
        describe_body.extend_from_slice(&4096u64.to_be_bytes());
        describe_body.extend_from_slice(&0u16.to_be_bytes());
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
            session_id: 88,
        }
        .encode(&describe_body);
        write_frame(&mut stream, &describe_response).expect("write describe response");

        let read = read_next_request(&mut stream, &mut buffer, ClientOperationCode::ReadAt);
        let read_header = crate::protocol_client::parse_request_header(&read).expect("parse read");
        assert_eq!(read_header.op_code, ClientOperationCode::ReadAt);
        assert_eq!(read_header.session_id, 88);
        let read_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::ReadAt,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: read_header.request_id,
            session_id: 88,
        }
        .encode(&[0, b'O', b'K']);
        write_frame(&mut stream, &read_response).expect("write read response");
        thread::sleep(Duration::from_millis(100));
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection
        .connect()
        .expect("initial connection should succeed");
    let session = DiskSession::new_with_auto_reconnect(
        connection.clone(),
        77,
        default_runtime_config_handle(),
        AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
        crate::session_opener::compact_versions_for_cache(false),
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [9u8; 16],
        },
    )
    .expect("reconnecting session should build");

    let (result_tx, result_rx) = std::sync::mpsc::channel();
    let read_session = session.clone();
    let reader = thread::spawn(move || {
        let mut buffer = [0u8; 2];
        let result = read_session.read_at(0, &mut buffer).map(|_| buffer);
        result_tx.send(result).expect("send read result");
    });
    let read_result = result_rx
        .recv_timeout(Duration::from_secs(2))
        .expect("read should complete after reconnect")
        .expect("read should succeed after reconnect");
    assert_eq!(&read_result, b"OK");
    reader.join().expect("reader should join");
    assert_eq!(session.session_id(), 88);
    assert!(session.try_diagnostic_snapshot().reconnect_generation >= 2);
    session.close().expect("session close should succeed");
    let _ = connection.close();
    server.join().expect("server should join");
}

#[test]
fn reconnecting_disk_session_marks_only_itself_terminal_on_metadata_mismatch() {
    let claim_code =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener
        .local_addr()
        .expect("local address should be available");
    let (drop_first_tx, drop_first_rx) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut first, _) = listener.accept().expect("initial connection should arrive");
        expect_client_hello(&mut first);
        drop_first_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("test should release the initial connection");
        drop(first);

        let (mut stream, _) = listener.accept().expect("reconnect should arrive");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_reconnect_open_with_metadata(&mut stream, &mut buffer, 2, 88, 8192, false);
        thread::sleep(Duration::from_millis(100));
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection
        .connect()
        .expect("initial connection should succeed");
    let session = DiskSession::new_with_auto_reconnect(
        connection.clone(),
        77,
        default_runtime_config_handle(),
        AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
        crate::session_opener::compact_versions_for_cache(false),
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [9u8; 16],
        },
    )
    .expect("reconnecting session should build");
    drop_first_tx
        .send(())
        .expect("test should release the initial connection");

    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    while !session.is_terminal() {
        assert!(
            std::time::Instant::now() < deadline,
            "metadata mismatch should terminate the logical session"
        );
        thread::sleep(Duration::from_millis(1));
    }
    assert!(!session.is_reconnecting());
    assert_eq!(
        session.ensure_usable(),
        Err(NetworkClientError::InvalidState(
            "reconnect_metadata_mismatch"
        ))
    );

    session.close().expect("terminal session should close");
    let _ = connection.close();
    server.join().expect("server should join");
}

#[test]
fn reconnecting_disk_session_retries_temporary_open_rejection_on_same_connection() {
    let claim_code =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener
        .local_addr()
        .expect("local address should be available");
    let server = thread::spawn(move || {
        let (mut first, _) = listener.accept().expect("initial connection should arrive");
        expect_client_hello(&mut first);
        thread::sleep(Duration::from_millis(25));
        drop(first);

        let (mut stream, _) = listener.accept().expect("reconnect should arrive");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_reconnect_open_rejected(&mut stream, &mut buffer);
        serve_reconnect_open(&mut stream, &mut buffer, 3, 88);

        // Hold the socket until the client closes it. A fixed sleep lets a
        // slow test runner observe the disconnect before the reconnect
        // assertion and reset the session state underneath it.
        let mut drain = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        while read_frame_into(&mut stream, &mut drain).is_ok() {}
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection
        .connect()
        .expect("initial connection should succeed");
    let session = DiskSession::new_with_auto_reconnect(
        connection.clone(),
        77,
        default_runtime_config_handle(),
        AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
        crate::session_opener::compact_versions_for_cache(false),
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [9u8; 16],
        },
    )
    .expect("reconnecting session should build");

    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    while session.session_id() != 88 {
        assert!(
            std::time::Instant::now() < deadline,
            "temporary open rejection should be retried"
        );
        thread::sleep(Duration::from_millis(1));
    }
    assert_eq!(session.session_id(), 88);
    assert_eq!(session.try_diagnostic_snapshot().reconnect_attempt_count, 1);

    session.close().expect("session close should succeed");
    let _ = connection.close();
    server.join().expect("server should join");
}

#[test]
fn reconnecting_disk_session_close_wakes_blocked_io() {
    let claim_code =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener
        .local_addr()
        .expect("local address should be available");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("initial connection should arrive");
        expect_client_hello(&mut stream);
        thread::sleep(Duration::from_millis(25));
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection
        .connect()
        .expect("initial connection should succeed");
    let session = DiskSession::new_with_auto_reconnect(
        connection.clone(),
        77,
        default_runtime_config_handle(),
        AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
        crate::session_opener::compact_versions_for_cache(false),
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [9u8; 16],
        },
    )
    .expect("reconnecting session should build");

    let read_session = session.clone();
    let reader = thread::spawn(move || {
        let mut buffer = [0u8; 2];
        read_session.read_at(0, &mut buffer)
    });
    thread::sleep(Duration::from_millis(60));
    session.close().expect("session close should succeed");
    let error = reader
        .join()
        .expect("reader should join")
        .expect_err("blocked read should be cancelled by close");
    assert_eq!(error, NetworkClientError::SessionUnavailable);
    assert!(session.is_closed());
    let _ = connection.close();
    server.join().expect("server should join");
}

#[test]
fn reconnecting_disk_sessions_share_one_physical_reconnect() {
    let first_claim =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
    let second_claim =
        "B1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener
        .local_addr()
        .expect("local address should be available");
    let (drop_tx, drop_rx) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut initial, _) = listener.accept().expect("initial connection should arrive");
        expect_client_hello(&mut initial);
        drop_rx.recv().expect("disconnect signal should arrive");
        drop(initial);

        let (mut stream, _) = listener.accept().expect("one reconnect should arrive");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_reconnect_open(&mut stream, &mut buffer, 2, 88);
        serve_reconnect_open(&mut stream, &mut buffer, 3, 89);

        for _ in 0..2 {
            let read = read_next_request(&mut stream, &mut buffer, ClientOperationCode::ReadAt);
            let header = crate::protocol_client::parse_request_header(&read).expect("parse read");
            assert!(matches!(header.session_id, 88 | 89));
            let data = if header.session_id == 88 { b"A" } else { b"B" };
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
            .encode(&[0, data[0]]);
            write_frame(&mut stream, &response).expect("write read response");
        }
        thread::sleep(Duration::from_millis(50));
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection
        .begin_session_open()
        .expect("begin second initial session");
    connection
        .finish_session_open(78)
        .expect("finish second initial session");
    connection
        .connect()
        .expect("initial connection should succeed");
    let runtime = GatewayRuntime::new(connection.clone());
    let metadata = SessionMetadata {
        disk_size_bytes: 4096,
        read_only: false,
        backend_id: [9u8; 16],
    };
    let first = DiskSession::new_with_auto_reconnect_in_runtime(
        connection.clone(),
        77,
        default_runtime_config_handle(),
        AuthCredentials::from_claim_code(first_claim).expect("first credentials should parse"),
        crate::session_opener::compact_versions_for_cache(false),
        metadata,
        runtime.clone(),
    )
    .expect("first session should build");
    let second = DiskSession::new_with_auto_reconnect_in_runtime(
        connection.clone(),
        78,
        default_runtime_config_handle(),
        AuthCredentials::from_claim_code(second_claim).expect("second credentials should parse"),
        crate::session_opener::compact_versions_for_cache(false),
        metadata,
        runtime.clone(),
    )
    .expect("second session should build");

    drop_tx.send(()).expect("disconnect signal should send");
    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    while (first.session_id(), second.session_id()) != (88, 89) {
        assert!(
            std::time::Instant::now() < deadline,
            "both sessions should be restored"
        );
        thread::sleep(Duration::from_millis(1));
    }
    let first_reader = thread::spawn({
        let first = first.clone();
        move || {
            let mut value = [0u8; 1];
            first.read_at(0, &mut value).map(|_| value)
        }
    });
    let second_reader = thread::spawn({
        let second = second.clone();
        move || {
            let mut value = [0u8; 1];
            second.read_at(0, &mut value).map(|_| value)
        }
    });

    assert_eq!(
        first_reader.join().expect("first reader should join"),
        Ok(*b"A")
    );
    assert_eq!(
        second_reader.join().expect("second reader should join"),
        Ok(*b"B")
    );
    assert_eq!(first.session_id(), 88);
    assert_eq!(second.session_id(), 89);
    let first_snapshot = first.try_diagnostic_snapshot();
    let second_snapshot = second.try_diagnostic_snapshot();
    assert_eq!(
        first_snapshot.reconnect_generation,
        second_snapshot.reconnect_generation
    );
    assert_eq!(first_snapshot.reconnect_attempt_count, 1);
    assert_eq!(second_snapshot.reconnect_attempt_count, 1);

    first.close().expect("first close should succeed");
    second.close().expect("second close should succeed");
    runtime.close();
    server.join().expect("server should join");
}

#[test]
fn disk_session_close_sends_notice_and_marks_closed() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        loop {
            let payload = read_frame_into(&mut stream, &mut buffer)
                .expect("read frame should succeed")
                .to_vec();
            let header =
                crate::protocol_client::parse_header(&payload).expect("parse frame header");
            match header.op_code {
                ClientOperationCode::ConnHeartbeat => {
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
                    write_frame(&mut stream, &response)
                        .expect("write heartbeat response should succeed");
                }
                ClientOperationCode::SessionCloseNotice => {
                    assert_eq!(header.flags, crate::protocol_client::FLAG_NOTICE);
                    assert_eq!(header.request_id, 0);
                    assert_eq!(header.session_id, 77);
                    assert_eq!(
                        &payload[HEADER_SIZE..],
                        &SESSION_CLOSE_REASON_NORMAL_CLOSE.to_be_bytes()
                    );
                    return;
                }
                other => panic!("unexpected op code: {other:?}"),
            }
        }
    });

    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");

    session.close().expect("close should succeed");
    assert!(session.is_closed());
    let mut read_buffer = [0u8; 1];
    assert_eq!(
        session
            .read_at(0, &mut read_buffer)
            .expect_err("closed session read should fail")
            .to_string(),
        "session-unavailable"
    );
    assert_eq!(
        session
            .write_at(0, b"x")
            .expect_err("closed session write should fail")
            .to_string(),
        "session-unavailable"
    );
    assert_eq!(connection.pending_request_count(), 0);

    server.join().expect("server should join");
    connection.close().expect("close should succeed");
}

#[test]
fn disk_session_marks_itself_terminal_after_session_is_cleared() {
    let connection = staged_connection("zydn://127.0.0.1:1", 77);
    let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
        .expect("session should build");

    connection.clear_session(77);

    let error = session
        .ensure_usable()
        .expect_err("cleared session should fail");
    assert_eq!(error.to_string(), "session-unavailable");
    assert!(session.is_terminal());
    assert!(session.is_closed());
}

#[test]
fn disk_session_maps_gateway_io_statuses_to_network_errors() {
    assert_eq!(
        map_data_plane_error(ProtocolClientError::GatewayStatus(
            ProtocolStatusCode::ErrIoOutOfRange
        )),
        NetworkClientError::InvalidIo("out_of_range")
    );
    assert_eq!(
        map_data_plane_error(ProtocolClientError::GatewayStatus(
            ProtocolStatusCode::ErrIoTooLarge
        )),
        NetworkClientError::InvalidIo("too_large")
    );
    assert_eq!(
        map_data_plane_error(ProtocolClientError::GatewayStatus(
            ProtocolStatusCode::ErrIoReadOnly
        )),
        NetworkClientError::InvalidIo("read_only")
    );
    assert_eq!(
        map_data_plane_error(ProtocolClientError::GatewayStatus(
            ProtocolStatusCode::ErrIoFailed
        )),
        NetworkClientError::IoFailed
    );
}
