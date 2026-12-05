use super::BOOTSTRAP_TIMEOUT;
use super::BootstrapBudget;
use super::GatewayConnection;
use super::PendingRequest;
use super::complete_tls_handshake;
use super::hello_timeout_error;
use super::tls_handshake_timeout_error;
use crate::config::ServerUrl;
use crate::diagnostics::monotonic_micros;
use crate::error::NetworkClientError;
use crate::hello_client::expect_client_hello;
use crate::protocol_client::ClientOperationCode;
use crate::protocol_client::FLAG_NOTICE;
use crate::protocol_client::FLAG_RESPONSE;
use crate::protocol_client::PROTOCOL_VERSION;
use crate::protocol_client::ProtocolClientError;
use crate::protocol_client::ProtocolHeader;
use crate::protocol_client::ProtocolStatusCode;
use crate::protocol_client::SessionCloseNotice;
use crate::transport_client::MAX_FRAME_PAYLOAD_BYTES;
use crate::transport_client::read_frame_into;
use crate::transport_client::write_frame;
use std::net::TcpListener;
use std::net::TcpStream;
use std::sync::Arc;
use std::sync::Barrier;
use std::sync::Mutex;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use rustls::ClientConfig;
use rustls::ClientConnection;
use rustls::RootCertStore;
use rustls::pki_types::ServerName;

#[test]
fn gateway_diagnostic_snapshot_reports_oldest_pending_request_without_waiting() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    connection
        .begin_session_open()
        .expect("session open should begin");
    connection
        .finish_session_open(71)
        .expect("session open should finish");
    let (response_tx, _response_rx) = mpsc::sync_channel(1);
    connection
        .pending_requests
        .lock()
        .expect("pending requests should not be poisoned")
        .insert(
            91,
            PendingRequest {
                op_code: ClientOperationCode::ReadAt,
                session_id: 71,
                offset: 4096,
                length: 8192,
                submitted_micros: monotonic_micros().saturating_sub(100),
                response_tx,
            },
        );

    let snapshot = connection.try_diagnostic_snapshot();
    assert!(snapshot.pending_available);
    assert_eq!(snapshot.pending_request_count, 1);
    assert_eq!(snapshot.oldest_request_id, 91);
    assert_eq!(snapshot.oldest_request_session_id, 71);
    assert_eq!(snapshot.oldest_request_offset, 4096);
    assert_eq!(snapshot.oldest_request_length, 8192);
    assert!(snapshot.lifecycle_available);
    assert_eq!(snapshot.active_session_count, 1);

    let pending_guard = connection
        .pending_requests
        .lock()
        .expect("pending requests should not be poisoned");
    let contended = connection.try_diagnostic_snapshot();
    assert!(!contended.pending_available);
    assert!(contended.lifecycle_available);
    drop(pending_guard);
}

#[test]
fn disconnect_observer_receives_the_scene_before_pending_requests_are_cleared() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    let (response_tx, _response_rx) = mpsc::sync_channel(1);
    connection
        .pending_requests
        .lock()
        .expect("pending requests should not be poisoned")
        .insert(
            92,
            PendingRequest {
                op_code: ClientOperationCode::WriteAt,
                session_id: 72,
                offset: 12288,
                length: 4096,
                submitted_micros: monotonic_micros(),
                response_tx,
            },
        );
    let (diagnostic_tx, diagnostic_rx) = mpsc::sync_channel(1);
    connection.set_disconnect_observer(Some(Arc::new(move |snapshot| {
        diagnostic_tx
            .send(snapshot)
            .expect("disconnect diagnostic receiver should remain alive");
    })));

    connection.handle_disconnect(NetworkClientError::Transport("probe".to_string()));

    let diagnostic = diagnostic_rx
        .recv_timeout(Duration::from_secs(1))
        .expect("disconnect observer should receive a snapshot");
    assert_eq!(diagnostic.connection.pending_request_count, 1);
    assert_eq!(diagnostic.connection.oldest_request_id, 92);
    assert_eq!(connection.pending_request_count(), 0);
}

#[test]
fn gateway_connection_uses_plaintext_server_url() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
    });

    let server_url =
        ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
    let connection = GatewayConnection::new(server_url);
    connection
        .connect()
        .expect("plaintext hello should succeed");
    server.join().expect("server should join");
}

#[test]
fn bootstrap_uses_one_five_second_deadline_for_tls_and_hello() {
    assert_eq!(BOOTSTRAP_TIMEOUT, Duration::from_secs(5));

    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let server = thread::spawn(move || {
        let (_stream, _) = listener.accept().expect("accept should succeed");
        thread::sleep(Duration::from_millis(100));
    });

    let config = ClientConfig::builder_with_protocol_versions(&[
        &rustls::version::TLS13,
        &rustls::version::TLS12,
    ])
    .with_root_certificates(RootCertStore::empty())
    .with_no_client_auth();
    let server_name =
        ServerName::try_from("localhost".to_string()).expect("server name should be valid");
    let mut tls_connection =
        ClientConnection::new(Arc::new(config), server_name).expect("TLS client should build");
    let mut stream = TcpStream::connect(address).expect("connect should succeed");

    let started = Instant::now();
    let error = complete_tls_handshake(&mut tls_connection, &mut stream, Duration::from_millis(20))
        .expect_err("stalled TLS handshake should time out");
    assert!(error.to_string().contains("tls-handshake-timeout"));
    assert!(started.elapsed() < Duration::from_millis(500));

    server.join().expect("server should join");
}

#[test]
fn shared_bootstrap_budget_shrinks_after_each_slow_step() {
    let budget = BootstrapBudget::new(Duration::from_millis(200));
    let first = budget
        .run(tls_handshake_timeout_error, |remaining| {
            thread::sleep(Duration::from_millis(120));
            Ok(remaining)
        })
        .expect("simulated TLS step should complete");
    let second = budget
        .remaining(hello_timeout_error)
        .expect("budget should still have time for Hello");

    assert!(first <= Duration::from_millis(200));
    assert!(second < first);
    assert!(second <= Duration::from_millis(120));
}

#[test]
fn exhausted_bootstrap_budget_uses_existing_timeout_errors() {
    let budget = BootstrapBudget::new(Duration::from_millis(20));
    thread::sleep(Duration::from_millis(40));

    let mut tls_step_ran = false;
    let tls_error = budget
        .run(tls_handshake_timeout_error, |_| {
            tls_step_ran = true;
            Ok::<(), NetworkClientError>(())
        })
        .expect_err("TLS should not run on an exhausted budget");
    assert!(!tls_step_ran);
    assert!(tls_error.to_string().contains("tls-handshake-timeout"));

    let hello_error = budget
        .run(hello_timeout_error, |_| Ok::<(), NetworkClientError>(()))
        .expect_err("Hello should not run on an exhausted budget");
    assert_eq!(hello_error, NetworkClientError::SessionUnavailable);
}

#[test]
fn slow_tls_consumes_the_shared_bootstrap_budget_before_hello() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let server = thread::spawn(move || {
        let (_stream, _) = listener.accept().expect("accept should succeed");
        thread::sleep(Duration::from_millis(200));
    });

    let config = ClientConfig::builder_with_protocol_versions(&[
        &rustls::version::TLS13,
        &rustls::version::TLS12,
    ])
    .with_root_certificates(RootCertStore::empty())
    .with_no_client_auth();
    let server_name =
        ServerName::try_from("localhost".to_string()).expect("server name should be valid");
    let mut tls_connection =
        ClientConnection::new(Arc::new(config), server_name).expect("TLS client should build");
    let mut stream = TcpStream::connect(address).expect("connect should succeed");

    let budget = BootstrapBudget::new(Duration::from_millis(40));
    let started = Instant::now();
    let tls_error = budget
        .run(tls_handshake_timeout_error, |remaining| {
            complete_tls_handshake(&mut tls_connection, &mut stream, remaining)
        })
        .expect_err("stalled TLS handshake should exhaust the budget");
    assert!(tls_error.to_string().contains("tls-handshake-timeout"));

    // TLS spent the whole budget, so Hello must not receive a fresh window.
    // Allow the clock to move past the deadline by the timeout granularity.
    thread::sleep(Duration::from_millis(5));
    let hello_error = budget
        .run(hello_timeout_error, |_| Ok::<(), NetworkClientError>(()))
        .expect_err("Hello must not start a second timeout");
    assert_eq!(hello_error, NetworkClientError::SessionUnavailable);
    assert!(started.elapsed() < Duration::from_millis(500));

    server.join().expect("server should join");
}

#[test]
fn plaintext_hello_uses_the_remaining_bootstrap_budget() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let server = thread::spawn(move || {
        let (stream, _) = listener.accept().expect("accept should succeed");
        thread::sleep(Duration::from_millis(300));
        let _ = stream.shutdown(std::net::Shutdown::Both);
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    let started = Instant::now();
    let error = connection
        .connect_with_bootstrap_timeout(Duration::from_millis(40))
        .expect_err("a stalled plaintext Hello must respect the bootstrap budget");
    assert_eq!(error, NetworkClientError::SessionUnavailable);
    assert!(started.elapsed() < Duration::from_millis(250));

    server.join().expect("server should join");
}

#[test]
fn gateway_connection_plaintext_rejects_non_empty_hello_response() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        let (version, message_type, status, body) = {
            let mut header = [0u8; 12];
            std::io::Read::read_exact(&mut stream, &mut header).expect("read hello");
            let body_len = u32::from_be_bytes(header[8..12].try_into().unwrap()) as usize;
            let mut body = vec![0; body_len];
            std::io::Read::read_exact(&mut stream, &mut body).expect("read body");
            (
                header[4],
                header[5],
                u16::from_be_bytes([header[6], header[7]]),
                body,
            )
        };
        assert_eq!(
            (version, message_type, status),
            (crate::hello_client::HELLO_VERSION, 1, 0)
        );
        assert!(body.is_empty());
        std::io::Write::write_all(
            &mut stream,
            &[
                b'Y',
                b'D',
                b'H',
                b'L',
                crate::hello_client::HELLO_VERSION,
                2,
                0,
                0,
                0,
                0,
                0,
                7,
                b'i',
                b'n',
                b'v',
                b'a',
                b'l',
                b'i',
                b'd',
            ],
        )
        .expect("write hello response");
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    let error = connection
        .connect()
        .expect_err("non-empty Hello response should fail");
    assert!(error.to_string().contains("invalid-hello"));
    server.join().expect("server should join");
}

#[test]
fn gateway_connection_allows_multiple_sessions_without_persisting_authorized_phase() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");

    connection.begin_auth().expect("first auth should begin");
    connection.finish_auth().expect("first auth should finish");
    assert_eq!(connection.phase_name(), "idle");

    connection
        .begin_session_open()
        .expect("first open should begin");
    connection
        .finish_session_open(101)
        .expect("first open should finish");

    connection
        .begin_auth()
        .expect("second auth should begin even with an active session");
    connection.finish_auth().expect("second auth should finish");
    connection
        .begin_session_open()
        .expect("second open should begin");
    connection
        .finish_session_open(202)
        .expect("second open should finish");

    assert_eq!(connection.phase_name(), "idle");
    assert!(connection.is_session_active(101));
    assert!(connection.is_session_active(202));

    connection.clear_session(101);

    assert!(!connection.is_session_active(101));
    assert!(connection.is_session_active(202));
}

#[test]
fn gateway_connection_only_becomes_idle_closeable_after_sessions_and_grants_clear() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");

    assert!(connection.should_close_after_session_close());

    connection.begin_auth().expect("auth should begin");
    assert!(!connection.should_close_after_session_close());
    connection.fail_auth();
    assert!(connection.should_close_after_session_close());

    connection
        .register_auth_grant(31, "A1b2C3d4E5f6G7h8".to_string())
        .expect("grant should register");
    assert_eq!(connection.auth_grant_count(), 1);
    assert!(!connection.should_close_after_session_close());
    assert!(connection.consume_auth_grant(31));
    assert!(connection.should_close_after_session_close());

    connection
        .begin_session_open()
        .expect("session open should begin");
    assert!(!connection.should_close_after_session_close());
    connection.fail_session_open();
    assert!(connection.should_close_after_session_close());

    connection
        .begin_session_open()
        .expect("second session open should begin");
    connection
        .finish_session_open(501)
        .expect("second session open should finish");
    assert!(!connection.should_close_after_session_close());
    connection.clear_session(501);
    assert!(connection.should_close_after_session_close());
}

#[test]
fn gateway_connection_pairs_responses_by_request_id_under_concurrency() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

        let first = read_frame_into(&mut stream, &mut buffer)
            .expect("read first request should succeed")
            .to_vec();
        let second = read_frame_into(&mut stream, &mut buffer)
            .expect("read second request should succeed")
            .to_vec();

        let first_header =
            crate::protocol_client::parse_request_header(&first).expect("parse first header");
        let second_header =
            crate::protocol_client::parse_request_header(&second).expect("parse second header");

        let second_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: crate::protocol_client::HEADER_SIZE as u8,
            op_code: second_header.op_code,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: second_header.request_id,
            session_id: second_header.session_id,
        }
        .encode(b"second");
        write_frame(&mut stream, &second_response).expect("write second response should succeed");

        let first_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: crate::protocol_client::HEADER_SIZE as u8,
            op_code: first_header.op_code,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: first_header.request_id,
            session_id: first_header.session_id,
        }
        .encode(b"first");
        write_frame(&mut stream, &first_response).expect("write first response should succeed");
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    connection.connect().expect("connect should succeed");

    let request_one = ProtocolHeader::new_request(
        ClientOperationCode::ConnHeartbeat,
        connection.allocate_request_id(),
        0,
    )
    .expect("request one header")
    .encode(&[]);
    let request_two = ProtocolHeader::new_request(
        ClientOperationCode::SessionDescribe,
        connection.allocate_request_id(),
        7,
    )
    .expect("request two header")
    .encode(&[]);

    let future_one = connection
        .send_request(request_one)
        .expect("request one send should succeed");
    let future_two = connection
        .send_request(request_two)
        .expect("request two send should succeed");

    let response_two = future_two.recv().expect("response two should succeed");
    let response_one = future_one.recv().expect("response one should succeed");

    assert_eq!(
        &response_two[crate::protocol_client::HEADER_SIZE..],
        b"second"
    );
    assert_eq!(
        &response_one[crate::protocol_client::HEADER_SIZE..],
        b"first"
    );
    assert_eq!(connection.pending_request_count(), 0);

    connection.close().expect("close should succeed");
    server.join().expect("server thread should join");
}

#[test]
fn gateway_connection_fails_all_pending_when_transport_breaks() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        read_frame_into(&mut stream, &mut buffer).expect("request should arrive before disconnect");
        drop(stream);
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    connection.connect().expect("connect should succeed");

    let request = ProtocolHeader::new_request(ClientOperationCode::ConnHeartbeat, 1, 0)
        .expect("request header")
        .encode(&[]);
    let future = connection
        .send_request(request)
        .expect("send should succeed");

    let error = future.recv().expect_err("pending request should fail");
    assert_eq!(error.to_string(), "session-unavailable");
    assert_eq!(connection.pending_request_count(), 0);
    assert_eq!(connection.phase_name(), "idle");

    server.join().expect("server thread should join");
}

#[test]
fn gateway_connection_allocates_non_zero_request_ids() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    assert_eq!(connection.allocate_request_id(), 1);
    assert_eq!(connection.allocate_request_id(), 2);
    assert_eq!(connection.allocate_request_id(), 3);
}

#[test]
fn gateway_connection_rejects_duplicate_in_flight_request_id() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        thread::sleep(std::time::Duration::from_millis(200));
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    connection.connect().expect("connect should succeed");

    let request = ProtocolHeader::new_request(ClientOperationCode::ConnHeartbeat, 9, 0)
        .expect("request header")
        .encode(&[]);

    let _first = connection
        .send_request(request.clone())
        .expect("first send should succeed");
    let error = connection
        .send_request(request)
        .expect_err("duplicate request should fail");
    assert_eq!(error.to_string(), "pending-request-conflict: 9");

    let _ = connection.close();
    server.join().expect("server thread should join");
}

#[test]
fn gateway_connection_times_out_urgent_control_and_closes_connection() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        read_frame_into(&mut stream, &mut buffer).expect("urgent request should arrive");
        thread::sleep(Duration::from_millis(100));
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    connection.connect().expect("connect should succeed");

    let request = ProtocolHeader::new_request(ClientOperationCode::SessionDescribe, 401, 1)
        .expect("request header should be valid")
        .encode(&[]);
    let started = Instant::now();
    let error = connection
        .send_urgent_control_request_and_wait_with_timeout(request, Duration::from_millis(20))
        .expect_err("unanswered urgent control should time out");

    assert_eq!(error, NetworkClientError::SessionUnavailable);
    assert!(!connection.is_connected());
    assert_eq!(connection.pending_request_count(), 0);
    assert!(started.elapsed() < Duration::from_secs(1));

    server.join().expect("server thread should join");
}

#[test]
fn gateway_connection_calls_disconnect_handler_when_transport_breaks() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        drop(stream);
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    let (disconnect_tx, disconnect_rx) = mpsc::channel();
    connection.set_disconnect_handler(Some(Arc::new(move || {
        let _ = disconnect_tx.send(());
    })));
    connection.connect().expect("connect should succeed");

    disconnect_rx
        .recv_timeout(Duration::from_millis(200))
        .expect("disconnect handler should be called");

    server.join().expect("server should join");
}

#[test]
fn gateway_connection_disconnect_callback_can_reenter_registration() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    let callback_connection = Arc::clone(&connection);
    let (done_tx, done_rx) = mpsc::channel();
    connection.set_disconnect_handler(Some(Arc::new(move || {
        callback_connection.set_disconnect_handler(None);
        let _ = done_tx.send(());
    })));

    connection.handle_disconnect(NetworkClientError::SessionUnavailable);

    done_rx
        .recv_timeout(Duration::from_millis(200))
        .expect("disconnect callback should run without holding its registration lock");
}

#[test]
fn gateway_connection_freezes_lifecycle_after_disconnect() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    connection.begin_auth().expect("auth should begin");
    connection
        .register_auth_grant(31, "disk".to_string())
        .expect("grant should register");

    connection.handle_disconnect(NetworkClientError::SessionUnavailable);

    assert!(connection.begin_auth().is_err());
    assert!(connection.begin_session_open().is_err());
    assert!(connection.finish_auth().is_err());
    assert!(!connection.discard_auth_grant(31));
    assert!(connection.should_close_after_session_close());
}

#[test]
fn gateway_connection_releases_pending_requests_before_disconnect_handler_returns() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        read_frame_into(&mut stream, &mut buffer).expect("request should arrive");
        drop(stream);
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    let (entered_tx, entered_rx) = mpsc::channel();
    let release = Arc::new(Barrier::new(2));
    let callback_release = Arc::clone(&release);
    connection.set_disconnect_handler(Some(Arc::new(move || {
        let _ = entered_tx.send(());
        callback_release.wait();
    })));
    connection.connect().expect("connect should succeed");

    let request = ProtocolHeader::new_request(ClientOperationCode::ConnHeartbeat, 17, 0)
        .expect("request header should be valid")
        .encode(&[]);
    let future = connection
        .send_request(request)
        .expect("send should succeed");

    entered_rx
        .recv_timeout(Duration::from_millis(500))
        .expect("disconnect handler should start");
    let error = future
        .recv_timeout(Duration::from_millis(200))
        .expect_err("pending request should be released before callback returns");
    assert_eq!(error.to_string(), "session-unavailable");

    release.wait();
    server.join().expect("server thread should join");
}

#[test]
fn gateway_connection_reports_disconnect_error_before_plain_disconnect_event() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    let (error_tx, error_rx) = mpsc::channel();
    let (disconnect_tx, disconnect_rx) = mpsc::channel();
    connection.add_disconnect_error_handler(Arc::new(move |error| {
        let _ = error_tx.send(error);
    }));
    connection.set_disconnect_handler(Some(Arc::new(move || {
        let _ = disconnect_tx.send(());
    })));

    let expected = NetworkClientError::Protocol(ProtocolClientError::InvalidBody("probe"));
    connection.handle_disconnect(expected.clone());

    assert_eq!(
        error_rx
            .recv_timeout(Duration::from_millis(200))
            .expect("disconnect error handler should run"),
        expected
    );
    disconnect_rx
        .recv_timeout(Duration::from_millis(200))
        .expect("plain disconnect handler should run");
}

#[test]
fn gateway_connection_sends_periodic_conn_heartbeat() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let request = read_frame_into(&mut stream, &mut buffer)
            .expect("read heartbeat should succeed")
            .to_vec();
        let header =
            crate::protocol_client::parse_request_header(&request).expect("parse heartbeat header");
        assert_eq!(header.op_code, ClientOperationCode::ConnHeartbeat);
        assert!(request[crate::protocol_client::HEADER_SIZE..].is_empty());

        let response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: crate::protocol_client::HEADER_SIZE as u8,
            op_code: ClientOperationCode::ConnHeartbeat,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: header.request_id,
            session_id: 0,
        }
        .encode(&[]);
        write_frame(&mut stream, &response).expect("write heartbeat response should succeed");
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    connection.connect().expect("connect should succeed");
    thread::sleep(Duration::from_millis(120));
    let _ = connection.close();

    server.join().expect("server should join");
}

#[test]
fn gateway_connection_disconnects_when_conn_heartbeat_times_out() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let request = read_frame_into(&mut stream, &mut buffer)
            .expect("read heartbeat should succeed")
            .to_vec();
        let header =
            crate::protocol_client::parse_request_header(&request).expect("parse heartbeat header");
        assert_eq!(header.op_code, ClientOperationCode::ConnHeartbeat);
        thread::sleep(Duration::from_millis(300));
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    let (disconnect_tx, disconnect_rx) = mpsc::channel();
    connection.set_disconnect_handler(Some(Arc::new(move || {
        let _ = disconnect_tx.send(());
    })));
    connection.connect().expect("connect should succeed");

    disconnect_rx
        .recv_timeout(Duration::from_millis(500))
        .expect("disconnect handler should fire after heartbeat timeout");
    assert!(!connection.is_connected());

    server.join().expect("server should join");
}

#[test]
fn gateway_connection_emits_session_close_notice_and_clears_session() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    connection
        .begin_session_open()
        .expect("begin session open should succeed");
    connection
        .finish_session_open(77)
        .expect("finish session open should succeed");
    let (notice_tx, notice_rx) = mpsc::channel();
    connection.set_session_notice_handler(Some(Arc::new(move |notice| {
        let _ = notice_tx.send((notice.session_id, notice.reason_code));
    })));

    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: crate::protocol_client::HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionCloseNotice,
        flags: FLAG_NOTICE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 0,
        session_id: 77,
    }
    .encode(&1u16.to_be_bytes());
    connection
        .dispatch_response(payload)
        .expect("notice dispatch should succeed");

    assert_eq!(
        notice_rx
            .recv_timeout(Duration::from_millis(50))
            .expect("notice handler should fire"),
        (77, 1)
    );
    assert!(!connection.is_session_active(77));
}

#[test]
fn gateway_connection_emits_session_data_changed_notice_without_clearing_session() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    connection
        .begin_session_open()
        .expect("begin session open should succeed");
    connection
        .finish_session_open(77)
        .expect("finish session open should succeed");
    let (notice_tx, notice_rx) = mpsc::channel();
    connection.set_session_data_changed_handler(Some(Arc::new(move |notice| {
        let _ = notice_tx.send(notice.session_id);
    })));

    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: crate::protocol_client::HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionDataChangedNotice,
        flags: FLAG_NOTICE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 0,
        session_id: 77,
    }
    .encode(&[]);
    connection
        .dispatch_response(payload)
        .expect("notice dispatch should succeed");

    assert_eq!(
        notice_rx
            .recv_timeout(Duration::from_millis(50))
            .expect("data changed handler should fire"),
        77
    );
    assert!(connection.is_session_active(77));
}

#[test]
fn gateway_connection_drops_data_changed_after_session_close() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    connection
        .begin_session_open()
        .expect("begin session open should succeed");
    connection
        .finish_session_open(77)
        .expect("finish session open should succeed");

    let close_notice = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: crate::protocol_client::HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionCloseNotice,
        flags: FLAG_NOTICE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 0,
        session_id: 77,
    }
    .encode(&1u16.to_be_bytes());
    connection
        .dispatch_response(close_notice)
        .expect("close notice should dispatch");

    let callback_count = Arc::new(AtomicUsize::new(0));
    let callback_count_for_handler = Arc::clone(&callback_count);
    connection.set_session_data_changed_handler(Some(Arc::new(move |_| {
        callback_count_for_handler.fetch_add(1, Ordering::SeqCst);
    })));

    let data_changed_notice = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: crate::protocol_client::HEADER_SIZE as u8,
        op_code: ClientOperationCode::SessionDataChangedNotice,
        flags: FLAG_NOTICE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 0,
        session_id: 77,
    }
    .encode(&[]);
    connection
        .dispatch_response(data_changed_notice)
        .expect("stale data changed notice should be ignored");

    assert_eq!(callback_count.load(Ordering::SeqCst), 0);
    assert!(!connection.is_session_active(77));
}

#[test]
fn gateway_connection_drops_queued_notices_after_disconnect() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let (callback_entered_tx, callback_entered_rx) = mpsc::channel();
    let (callback_finished_tx, callback_finished_rx) = mpsc::channel();

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);

        let first = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: crate::protocol_client::HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionDataChangedNotice,
            flags: FLAG_NOTICE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: 0,
            session_id: 11,
        }
        .encode(&[]);
        write_frame(&mut stream, &first).expect("first notice should be written");

        callback_entered_rx
            .recv_timeout(Duration::from_secs(1))
            .expect("first callback should start");

        let second = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: crate::protocol_client::HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionDataChangedNotice,
            flags: FLAG_NOTICE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: 0,
            session_id: 12,
        }
        .encode(&[]);
        write_frame(&mut stream, &second).expect("second notice should be written");
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    let (release_tx, release_rx) = mpsc::channel();
    let release_rx = Arc::new(Mutex::new(release_rx));
    let callback_count = Arc::new(AtomicUsize::new(0));
    let callback_count_for_handler = Arc::clone(&callback_count);
    let release_rx_for_handler = Arc::clone(&release_rx);
    let callback_connection = Arc::clone(&connection);
    connection.set_session_data_changed_handler(Some(Arc::new(move |_| {
        callback_count_for_handler.fetch_add(1, Ordering::SeqCst);
        let _ = callback_entered_tx.send(());
        let _ = release_rx_for_handler
            .lock()
            .expect("release receiver should not be poisoned")
            .recv();
        let write_rejected = callback_connection
            .send_session_close_notice(SessionCloseNotice {
                session_id: 11,
                reason_code: 1,
            })
            .is_err();
        let lifecycle_rejected = callback_connection.begin_auth().is_err();
        let _ = callback_finished_tx.send((write_rejected, lifecycle_rejected));
    })));

    connection
        .begin_session_open()
        .expect("begin session open should succeed");
    connection
        .finish_session_open(11)
        .expect("finish session open should succeed");

    connection.connect().expect("connect should succeed");
    let disconnect_deadline = Instant::now() + Duration::from_secs(1);
    while connection.is_connected() && Instant::now() < disconnect_deadline {
        thread::sleep(Duration::from_millis(5));
    }
    assert!(
        !connection.is_connected(),
        "connection should close after server disconnect"
    );

    release_tx.send(()).expect("release first callback");
    let (write_rejected, lifecycle_rejected) = callback_finished_rx
        .recv_timeout(Duration::from_secs(1))
        .expect("callback should finish after release");
    assert!(write_rejected, "callback wrote to the closed transport");
    assert!(
        lifecycle_rejected,
        "callback changed lifecycle after disconnect"
    );
    assert_eq!(callback_count.load(Ordering::SeqCst), 1);

    server.join().expect("server should join");
}

#[test]
fn gateway_connection_sends_session_close_notice_without_pending_request() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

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
                        header_len: crate::protocol_client::HEADER_SIZE as u8,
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
                    assert_eq!(header.flags, FLAG_NOTICE);
                    assert_eq!(header.request_id, 0);
                    assert_eq!(header.session_id, 41);
                    assert_eq!(
                        &payload[crate::protocol_client::HEADER_SIZE..],
                        &5u16.to_be_bytes()
                    );
                    return;
                }
                other => panic!("unexpected op code: {other:?}"),
            }
        }
    });

    let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
    connection.connect().expect("connect should succeed");
    connection
        .send_session_close_notice(SessionCloseNotice {
            session_id: 41,
            reason_code: 5,
        })
        .expect("notice send should succeed");

    assert_eq!(connection.pending_request_count(), 0);

    server.join().expect("server should join");
    let _ = connection.close();
}
