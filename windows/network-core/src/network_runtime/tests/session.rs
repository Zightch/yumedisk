//! Session opening, generation and runtime lifecycle tests.

use super::*;
use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::MatrixEvent;
use crate::protocol_client::SessionDataChangedNotice;
use crate::session_opener::compact_versions_for_cache;
use std::net::TcpListener;
use std::thread;

#[test]
fn open_session_runs_attach_in_core_and_publishes_matrix_binding() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let server = thread::spawn(move || {
        let (stream, _) = listener.accept().expect("connection should be accepted");
        serve_initial_attach(stream);
    });

    let runtime = NetworkRuntime::new();
    let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let opened = runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(11),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Disabled,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("core attach should succeed");

    assert_eq!(opened.disk_id, "A1b2C3d4E5f6G7h8");
    assert_eq!(opened.metadata.disk_size_bytes, 4096);
    let snapshot = runtime
        .session_snapshot(LogicalSessionId::new(11))
        .expect("logical session should be registered");
    assert_eq!(
        snapshot.phase,
        crate::matrix_runtime::SessionPhase::Ready(ConnectionGeneration::new(1))
    );
    assert_eq!(snapshot.binding.unwrap().wire_session_id, 77);

    runtime.close_all();
    server.join().expect("server should join");
}

#[test]
fn auto_session_reconnect_updates_matrix_to_the_new_generation() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let server = thread::spawn(move || {
        let (first, _) = listener
            .accept()
            .expect("first connection should be accepted");
        serve_initial_attach(first);
        let (second, _) = listener
            .accept()
            .expect("replacement connection should be accepted");
        serve_initial_attach(second);
    });

    let runtime = NetworkRuntime::new();
    let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    runtime
        .open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(12),
            server_url: server_url.clone(),
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
        .expect("initial auto session should open");

    let mut recovered = false;
    for _ in 0..200 {
        if runtime
            .session_snapshot(LogicalSessionId::new(12))
            .is_some_and(|state| {
                state.phase
                    == crate::matrix_runtime::SessionPhase::Ready(ConnectionGeneration::new(2))
            })
        {
            recovered = true;
            break;
        }
        thread::sleep(Duration::from_millis(10));
    }
    assert!(recovered, "logical session should bind to generation two");

    runtime.close_all();
    server.join().expect("server should join");
}

#[test]
fn runtime_events_use_logical_identity_and_reject_stale_generation() {
    let runtime = NetworkRuntime::new();
    let endpoint = EndpointKey::from_canonical("zydn://example.test:9736".to_owned());
    let logical_id = LogicalSessionId::new(41);
    let generation = ConnectionGeneration::new(2);
    {
        let mut matrix = runtime
            .inner
            .matrix
            .lock()
            .expect("matrix should not be poisoned");
        let revision = matrix
            .register_session(logical_id, endpoint.clone(), ReconnectPolicy::Auto)
            .expect("session should register");
        matrix
            .apply(MatrixEvent::ConnectionOnline {
                endpoint: endpoint.clone(),
                generation,
            })
            .expect("endpoint should become online");
        matrix
            .apply(MatrixEvent::SessionBindingReady {
                session: logical_id,
                revision,
                generation,
                wire_session_id: 71,
            })
            .expect("session should bind");
    }

    let events = Arc::new(Mutex::new(Vec::new()));
    let captured = Arc::clone(&events);
    runtime.set_event_handler(Some(Arc::new(move |event| {
        captured
            .lock()
            .expect("events should not be poisoned")
            .push(event);
    })));

    runtime.handle_session_data_changed(
        &endpoint,
        ConnectionGeneration::new(1),
        SessionDataChangedNotice { session_id: 71 },
    );
    runtime.handle_session_data_changed(
        &endpoint,
        generation,
        SessionDataChangedNotice { session_id: 71 },
    );
    runtime.mark_session_terminal(logical_id, NetworkClientError::OpenRejected);

    let events = events.lock().expect("events should not be poisoned");
    assert_eq!(events.len(), 2);
    assert!(matches!(
        &events[0],
        NetworkRuntimeEvent::SessionDataChanged { logical_session_id }
            if *logical_session_id == logical_id
    ));
    assert!(matches!(
        &events[1],
        NetworkRuntimeEvent::SessionTerminal {
            logical_session_id,
            error: NetworkClientError::OpenRejected,
        } if *logical_session_id == logical_id
    ));
}

#[test]
fn shutdown_prevents_an_inflight_open_from_publishing_a_session() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let (hello_seen_sender, hello_seen_receiver) = std::sync::mpsc::channel();
    let (release_sender, release_receiver) = std::sync::mpsc::channel();
    let (closed_sender, closed_receiver) = std::sync::mpsc::channel();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        let mut hello = [0_u8; 12];
        std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
        assert_eq!(&hello[0..4], b"YDHL");
        assert_eq!(hello[4], crate::hello_client::HELLO_VERSION);
        assert_eq!(hello[5], 1);
        hello_seen_sender
            .send(())
            .expect("hello signal should send");
        release_receiver
            .recv()
            .expect("release signal should arrive");
        let _ = std::io::Write::write_all(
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
                0,
            ],
        );
        let mut byte = [0_u8; 1];
        while std::io::Read::read(&mut stream, &mut byte).unwrap_or(0) != 0 {}
        closed_sender.send(()).expect("close signal should send");
    });

    let runtime = NetworkRuntime::new();
    let open_runtime = runtime.clone();
    let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let endpoint = EndpointKey::new(&server_url);
    let open = thread::spawn(move || {
        open_runtime.open_session(NetworkSessionRequest {
            logical_session_id: LogicalSessionId::new(91),
            server_url,
            credentials: AuthCredentials::from_claim_code(CLAIM_CODE)
                .expect("claim code should parse"),
            reconnect: ReconnectPolicy::Auto,
            runtime_config: NetworkRuntimeConfigHandle::default(),
            compact_versions: compact_versions_for_cache(false),
        })
    });

    hello_seen_receiver
        .recv_timeout(Duration::from_secs(1))
        .expect("connect should reach hello");
    runtime.close_all();
    release_sender.send(()).expect("release signal should send");

    assert!(
        open.join().expect("open thread should join").is_err(),
        "inflight open must fail once shutdown begins"
    );
    assert!(
        runtime
            .session_snapshot(LogicalSessionId::new(91))
            .is_none()
    );
    assert!(runtime.endpoint_snapshot(&endpoint).is_none());
    assert_eq!(runtime.connection_counts(), (0, 0));
    closed_receiver
        .recv_timeout(Duration::from_secs(1))
        .expect("late connected socket must be closed during shutdown");
    server.join().expect("server should join");
}
