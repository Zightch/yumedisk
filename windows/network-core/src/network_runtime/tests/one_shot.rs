//! One-shot endpoint opening tests.

use super::*;
use crate::hello_client::expect_client_hello;
use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::EndpointPhase;
use crate::session_opener::compact_versions_for_cache;
use crate::transport_client::MAX_FRAME_PAYLOAD_BYTES;
use std::net::TcpListener;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;

#[test]
fn one_shot_open_exposes_one_shot_endpoint_phase() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let (hello_sender, hello_receiver) = std::sync::mpsc::channel();
    let (release_sender, release_receiver) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        let mut hello = [0_u8; 12];
        std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
        hello_sender.send(()).expect("hello signal should send");
        release_receiver
            .recv()
            .expect("release signal should arrive");
    });

    let runtime = NetworkRuntime::new();
    let open_runtime = runtime.clone();
    let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let endpoint = EndpointKey::new(&server_url);
    let open = thread::spawn(move || {
        open_runtime.open_session_one_shot(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(31),
            server_url,
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
    });

    hello_receiver
        .recv_timeout(Duration::from_secs(1))
        .expect("connect should reach hello");
    assert!(matches!(
        runtime
            .endpoint_snapshot(&endpoint)
            .expect("endpoint should exist")
            .phase,
        EndpointPhase::OneShotReconnecting(_)
    ));

    release_sender.send(()).expect("release signal should send");
    assert!(open.join().expect("open thread should join").is_err());
    assert_eq!(runtime.connection_counts(), (0, 0));
    server.join().expect("server should join");
}

#[test]
fn one_shot_open_reuses_an_online_auto_reconnect_endpoint() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let accepted = Arc::new(AtomicUsize::new(0));
    let accepted_server = Arc::clone(&accepted);
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        expect_client_hello(&mut stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_attach(&mut stream, &mut buffer, 77);
        serve_attach(&mut stream, &mut buffer, 78);
        let mut sink = [0_u8; 256];
        while std::io::Read::read(&mut stream, &mut sink).unwrap_or(0) != 0 {}
    });

    let runtime = NetworkRuntime::new();
    let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let first = runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(51),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("initial session should open");
    let second = runtime
        .open_session_one_shot(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(52),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("one-shot session should reuse the endpoint");

    assert!(Arc::ptr_eq(
        first.session.connection(),
        second.session.connection()
    ));
    assert_eq!(accepted.load(Ordering::Acquire), 1);
    assert_eq!(runtime.connection_counts(), (1, 1));
    assert_eq!(
        runtime
            .endpoint_snapshot(&EndpointKey::new(&server_url))
            .expect("endpoint should exist")
            .phase,
        EndpointPhase::Online(ConnectionGeneration::new(1))
    );
    assert_eq!(
        runtime
            .session_snapshot(LogicalSessionId::new(52))
            .expect("one-shot session should exist")
            .reconnect,
        ReconnectPolicy::Disabled
    );
    runtime
        .ensure_session_ready(LogicalSessionId::new(51))
        .expect("auto session should be ready");
    runtime
        .ensure_session_ready(LogicalSessionId::new(52))
        .expect("one-shot session should be ready");

    runtime.close_all();
    server.join().expect("server should join");
}

#[test]
fn one_shot_open_joins_an_auto_reconnect_attempt() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let accepted = Arc::new(AtomicUsize::new(0));
    let accepted_server = Arc::clone(&accepted);
    let (replacement_hello_tx, replacement_hello_rx) = std::sync::mpsc::channel();
    let (replacement_release_tx, replacement_release_rx) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (first, _) = listener
            .accept()
            .expect("first connection should be accepted");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        serve_initial_attach(first);

        let (mut replacement, _) = listener
            .accept()
            .expect("replacement connection should be accepted");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        let mut hello = [0_u8; 12];
        std::io::Read::read_exact(&mut replacement, &mut hello)
            .expect("replacement hello should arrive");
        replacement_hello_tx
            .send(())
            .expect("replacement hello signal should send");
        replacement_release_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("replacement release should arrive");
        std::io::Write::write_all(
            &mut replacement,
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
                0,
            ],
        )
        .expect("replacement hello response should send");
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        serve_attach(&mut replacement, &mut buffer, 88);
        serve_attach(&mut replacement, &mut buffer, 89);
        let mut sink = [0_u8; 256];
        while std::io::Read::read(&mut replacement, &mut sink).unwrap_or(0) != 0 {}
    });

    let runtime = NetworkRuntime::new();
    let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(61),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("initial session should open");
    replacement_hello_rx
        .recv_timeout(Duration::from_secs(3))
        .expect("replacement should start");
    assert!(matches!(
        runtime
            .endpoint_snapshot(&EndpointKey::new(&server_url))
            .expect("endpoint should exist")
            .phase,
        EndpointPhase::AutoReconnecting(_)
    ));

    let one_shot_runtime = runtime.clone();
    let one_shot_url = server_url.clone();
    let one_shot = thread::spawn(move || {
        one_shot_runtime.open_session_one_shot(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(62),
            server_url: one_shot_url,
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
    });
    thread::sleep(Duration::from_millis(20));
    assert_eq!(accepted.load(Ordering::Acquire), 2);
    replacement_release_tx
        .send(())
        .expect("replacement release should send");
    one_shot
        .join()
        .expect("one-shot open should join")
        .expect("one-shot open should reuse the replacement");

    for logical_id in [61, 62] {
        assert_eq!(
            runtime
                .session_snapshot(LogicalSessionId::new(logical_id))
                .expect("session should exist")
                .phase,
            crate::matrix_runtime::SessionPhase::Ready(ConnectionGeneration::new(2))
        );
    }
    assert_eq!(accepted.load(Ordering::Acquire), 2);
    assert_eq!(runtime.connection_counts(), (1, 1));

    runtime.close_all();
    server.join().expect("server should join");
}
