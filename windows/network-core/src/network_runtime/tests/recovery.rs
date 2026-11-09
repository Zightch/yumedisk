//! Route-lost session recovery tests.

use super::*;
use crate::hello_client::expect_client_hello;
use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::EndpointPhase;
use crate::matrix_runtime::SessionPhase;
use crate::protocol_client::ClientOperationCode;
use crate::protocol_client::FLAG_RESPONSE;
use crate::protocol_client::HEADER_SIZE;
use crate::protocol_client::PROTOCOL_VERSION;
use crate::protocol_client::ProtocolHeader;
use crate::protocol_client::ProtocolStatusCode;
use crate::protocol_client::SESSION_CLOSE_REASON_ROUTE_LOST;
use crate::protocol_client::SessionCloseNotice;
use crate::protocol_client::parse_request_header;
use crate::session_opener::compact_versions_for_cache;
use crate::transport_client::MAX_FRAME_PAYLOAD_BYTES;
use crate::transport_client::write_frame;
use std::net::TcpListener;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;

#[test]
fn route_lost_restores_only_the_affected_session_on_the_live_connection() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let accepted = Arc::new(AtomicUsize::new(0));
    let accepted_server = Arc::clone(&accepted);
    let (send_notice, receive_notice) = std::sync::mpsc::channel();
    let (notice_sent, wait_notice_sent) = std::sync::mpsc::channel();
    let (allow_restore, wait_allow_restore) = std::sync::mpsc::channel();
    let (restored, wait_restored) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_attach(&mut stream, &mut buffer, 71);
        serve_attach(&mut stream, &mut buffer, 72);

        receive_notice
            .recv_timeout(Duration::from_secs(2))
            .expect("route loss should be requested");
        write_frame(
            &mut stream,
            &SessionCloseNotice {
                session_id: 72,
                reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
            }
            .encode_notice()
            .expect("route loss notice should encode"),
        )
        .expect("route loss notice should send");
        notice_sent.send(()).expect("notice signal should send");

        wait_allow_restore
            .recv_timeout(Duration::from_secs(2))
            .expect("session restore should be released");
        serve_attach(&mut stream, &mut buffer, 73);
        restored.send(()).expect("restore signal should send");

        let mut sink = [0_u8; 256];
        while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
    });

    let runtime = NetworkRuntime::new();
    let server_url =
        ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
    let first = runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(71),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("first session should open");
    let second = runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(72),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("second session should open");
    assert!(Arc::ptr_eq(
        first.session.connection(),
        second.session.connection()
    ));

    send_notice.send(()).expect("route loss should trigger");
    wait_notice_sent
        .recv_timeout(Duration::from_secs(2))
        .expect("route loss notice should arrive");
    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let second_snapshot = runtime
            .session_snapshot(LogicalSessionId::new(72))
            .expect("second session should remain registered");
        if second_snapshot.phase == SessionPhase::WaitingConnection {
            break;
        }
        assert!(
            std::time::Instant::now() < deadline,
            "session should suspend"
        );
        thread::sleep(Duration::from_millis(5));
    }

    let endpoint = runtime
        .endpoint_snapshot(&EndpointKey::new(&server_url))
        .expect("endpoint should remain registered");
    assert_eq!(
        endpoint.phase,
        EndpointPhase::Online(ConnectionGeneration::new(1))
    );
    let first_snapshot = runtime
        .session_snapshot(LogicalSessionId::new(71))
        .expect("first session should remain registered");
    assert_eq!(
        first_snapshot.phase,
        SessionPhase::Ready(ConnectionGeneration::new(1))
    );
    runtime
        .ensure_session_ready(LogicalSessionId::new(71))
        .expect("unaffected session should remain ready");
    allow_restore
        .send(())
        .expect("session restore should continue");
    runtime
        .ensure_session_ready(LogicalSessionId::new(72))
        .expect("readiness gate should wait for the current restore round");
    assert_eq!(
        first_snapshot
            .binding
            .expect("first binding should remain")
            .wire_session_id,
        71
    );
    first
        .session
        .ensure_usable()
        .expect("unaffected session should remain usable");
    assert!(!second.session.is_reconnecting());
    assert_eq!(accepted.load(Ordering::Acquire), 1);

    wait_restored
        .recv_timeout(Duration::from_secs(2))
        .expect("session should restore");
    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let second_snapshot = runtime
            .session_snapshot(LogicalSessionId::new(72))
            .expect("second session should remain registered");
        if second_snapshot.phase == SessionPhase::Ready(ConnectionGeneration::new(1)) {
            assert_eq!(
                second_snapshot
                    .binding
                    .expect("replacement binding should exist")
                    .wire_session_id,
                73
            );
            break;
        }
        assert!(
            std::time::Instant::now() < deadline,
            "session should recover"
        );
        thread::sleep(Duration::from_millis(5));
    }
    assert_eq!(accepted.load(Ordering::Acquire), 1);
    assert_eq!(runtime.connection_counts(), (1, 1));

    runtime.close_all();
    server.join().expect("server should join");
}

#[test]
fn route_lost_retries_auth_start_failure_without_replacing_the_connection() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let accepted = Arc::new(AtomicUsize::new(0));
    let accepted_server = Arc::clone(&accepted);
    let (send_notice, receive_notice) = std::sync::mpsc::channel();
    let (auth_failed, wait_auth_failed) = std::sync::mpsc::channel();
    let (allow_restore, wait_allow_restore) = std::sync::mpsc::channel();
    let (restored, wait_restored) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_attach(&mut stream, &mut buffer, 81);

        receive_notice
            .recv_timeout(Duration::from_secs(2))
            .expect("route loss should be requested");
        write_frame(
            &mut stream,
            &SessionCloseNotice {
                session_id: 81,
                reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
            }
            .encode_notice()
            .expect("route loss notice should encode"),
        )
        .expect("route loss notice should send");

        let auth_start = read_next_auth_start(&mut stream, &mut buffer);
        let auth_start_header =
            parse_request_header(&auth_start).expect("retry auth start should parse");
        assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);
        write_frame(
            &mut stream,
            &ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::AuthStart,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::ErrAuthFailed,
                reserved: 0,
                request_id: auth_start_header.request_id,
                session_id: 0,
            }
            .encode(&[]),
        )
        .expect("temporary auth start failure should send");
        auth_failed
            .send(())
            .expect("auth failure signal should send");

        wait_allow_restore
            .recv_timeout(Duration::from_secs(2))
            .expect("session restore should be released");
        serve_attach(&mut stream, &mut buffer, 82);
        restored.send(()).expect("restore signal should send");

        let mut sink = [0_u8; 256];
        while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
    });

    let runtime = NetworkRuntime::new();
    let server_url =
        ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
    let opened = runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(81),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("session should open");

    send_notice.send(()).expect("route loss should trigger");
    wait_auth_failed
        .recv_timeout(Duration::from_secs(2))
        .expect("temporary auth failure should be observed");
    assert!(opened.session.is_reconnecting());
    assert!(!opened.session.is_terminal());
    assert_eq!(
        runtime
            .endpoint_snapshot(&EndpointKey::new(&server_url))
            .expect("endpoint should remain registered")
            .phase,
        EndpointPhase::Online(ConnectionGeneration::new(1))
    );
    assert_eq!(accepted.load(Ordering::Acquire), 1);

    allow_restore
        .send(())
        .expect("session restore should continue");
    wait_restored
        .recv_timeout(Duration::from_secs(2))
        .expect("session should restore");
    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let snapshot = runtime
            .session_snapshot(LogicalSessionId::new(81))
            .expect("session should remain registered");
        if snapshot.phase == SessionPhase::Ready(ConnectionGeneration::new(1)) {
            assert_eq!(
                snapshot
                    .binding
                    .expect("replacement binding should exist")
                    .wire_session_id,
                82
            );
            break;
        }
        assert!(
            std::time::Instant::now() < deadline,
            "session should recover"
        );
        thread::sleep(Duration::from_millis(5));
    }
    assert_eq!(accepted.load(Ordering::Acquire), 1);

    runtime.close_all();
    server.join().expect("server should join");
}

#[test]
fn route_lost_restore_transport_failure_escalates_to_one_endpoint_reconnect() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let accepted = Arc::new(AtomicUsize::new(0));
    let accepted_server = Arc::clone(&accepted);
    let (send_notice, receive_notice) = std::sync::mpsc::channel();
    let (restored, wait_restored) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut first, _) = listener.accept().expect("initial connection should arrive");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        expect_client_hello(&mut first);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_attach(&mut first, &mut buffer, 91);
        serve_attach(&mut first, &mut buffer, 92);

        receive_notice
            .recv_timeout(Duration::from_secs(2))
            .expect("route loss should be requested");
        write_frame(
            &mut first,
            &SessionCloseNotice {
                session_id: 92,
                reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
            }
            .encode_notice()
            .expect("route loss notice should encode"),
        )
        .expect("route loss notice should send");
        let auth_start = read_next_auth_start(&mut first, &mut buffer);
        assert_eq!(
            parse_request_header(&auth_start)
                .expect("restore auth start should parse")
                .op_code,
            ClientOperationCode::AuthStart
        );
        drop(first);

        let (mut replacement, _) = listener
            .accept()
            .expect("replacement connection should arrive");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        expect_client_hello(&mut replacement);
        serve_attach(&mut replacement, &mut buffer, 93);
        serve_attach(&mut replacement, &mut buffer, 94);
        restored.send(()).expect("restore signal should send");

        let mut sink = [0_u8; 256];
        while std::io::Read::read(&mut replacement, &mut sink).unwrap_or(0) != 0 {}
    });

    let runtime = NetworkRuntime::new();
    let server_url =
        ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
    for logical_id in [91, 92] {
        runtime
            .open_session(NetworkSessionRequest {
                logical_session_id: LogicalSessionId::new(logical_id),
                server_url: server_url.clone(),
                credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                    .expect("claim code should parse"),
                reconnect: ReconnectPolicy::Auto,
                runtime_config: NetworkRuntimeConfigHandle::default(),
                compact_versions: compact_versions_for_cache(false),
            })
            .expect("session should open");
    }

    send_notice.send(()).expect("route loss should trigger");
    wait_restored
        .recv_timeout(Duration::from_secs(4))
        .expect("endpoint should reconnect and restore both sessions");
    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let snapshots = [91, 92].map(|logical_id| {
            runtime
                .session_snapshot(LogicalSessionId::new(logical_id))
                .expect("session should remain registered")
        });
        if snapshots
            .iter()
            .all(|snapshot| snapshot.phase == SessionPhase::Ready(ConnectionGeneration::new(2)))
        {
            assert_eq!(
                snapshots[0]
                    .binding
                    .as_ref()
                    .expect("first replacement binding should exist")
                    .wire_session_id,
                93
            );
            assert_eq!(
                snapshots[1]
                    .binding
                    .as_ref()
                    .expect("second replacement binding should exist")
                    .wire_session_id,
                94
            );
            break;
        }
        assert!(
            std::time::Instant::now() < deadline,
            "both sessions should move to the replacement generation"
        );
        thread::sleep(Duration::from_millis(5));
    }
    assert_eq!(accepted.load(Ordering::Acquire), 2);
    assert_eq!(runtime.connection_counts(), (1, 1));

    runtime.close_all();
    server.join().expect("server should join");
}

#[test]
fn route_lost_is_terminal_for_a_session_without_auto_reconnect() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let (send_notice, receive_notice) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should arrive");
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_attach(&mut stream, &mut buffer, 101);
        receive_notice
            .recv_timeout(Duration::from_secs(2))
            .expect("route loss should be requested");
        write_frame(
            &mut stream,
            &SessionCloseNotice {
                session_id: 101,
                reason_code: SESSION_CLOSE_REASON_ROUTE_LOST,
            }
            .encode_notice()
            .expect("route loss notice should encode"),
        )
        .expect("route loss notice should send");
        let mut sink = [0_u8; 256];
        while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
    });

    let runtime = NetworkRuntime::new();
    let server_url =
        ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
    runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(101),
            server_url,
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Disabled,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("session should open");
    send_notice.send(()).expect("route loss should trigger");

    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    loop {
        let snapshot = runtime
            .session_snapshot(LogicalSessionId::new(101))
            .expect("session should remain registered");
        if snapshot.phase == SessionPhase::Terminal {
            break;
        }
        assert!(
            std::time::Instant::now() < deadline,
            "non-reconnecting session should become terminal"
        );
        thread::sleep(Duration::from_millis(5));
    }

    runtime.close_all();
    server.join().expect("server should join");
}
