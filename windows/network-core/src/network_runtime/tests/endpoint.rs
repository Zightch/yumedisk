//! Endpoint registry, idle release and attempt tracker tests.

use super::*;
use crate::hello_client::expect_client_hello;
use crate::matrix_runtime::EndpointPhase;
use std::net::TcpListener;
use std::sync::Condvar;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;

#[test]
fn concurrent_acquire_uses_one_endpoint_connection() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let accepted = Arc::new(AtomicUsize::new(0));
    let accepted_server = Arc::clone(&accepted);
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        accepted_server.fetch_add(1, Ordering::AcqRel);
        expect_client_hello(&mut stream);
        thread::sleep(Duration::from_millis(100));
    });

    let runtime = NetworkRuntime::new();
    let url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let first_runtime = runtime.clone();
    let first_url = url.clone();
    let first = thread::spawn(move || first_runtime.acquire_with_setup(&first_url, |_| {}));
    thread::sleep(Duration::from_millis(10));
    let second = runtime
        .acquire_with_setup(&url, |_| {})
        .expect("second acquire should wait for first");
    let first = first
        .join()
        .expect("first acquire should join")
        .expect("first acquire should succeed");
    assert!(Arc::ptr_eq(&first.connection, &second.connection));
    assert_eq!(accepted.load(Ordering::Acquire), 1);
    runtime.close_all();
    server.join().expect("server should join");
}

#[test]
fn different_endpoints_connect_without_blocking_each_other() {
    let first_listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let first_address = first_listener.local_addr().expect("address should exist");
    let second_listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let second_address = second_listener.local_addr().expect("address should exist");
    let (first_seen_tx, first_seen_rx) = std::sync::mpsc::channel();
    let (first_release_tx, first_release_rx) = std::sync::mpsc::channel();
    let (second_seen_tx, second_seen_rx) = std::sync::mpsc::channel();
    let (second_release_tx, second_release_rx) = std::sync::mpsc::channel();

    let first_server = thread::spawn(move || {
        let (mut stream, _) = first_listener
            .accept()
            .expect("connection should be accepted");
        let mut hello = [0_u8; 12];
        std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
        first_seen_tx.send(()).expect("hello signal should send");
        first_release_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("hello release should arrive");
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
                0,
            ],
        )
        .expect("hello response should send");
        let mut byte = [0_u8; 1];
        let _ = std::io::Read::read(&mut stream, &mut byte);
    });
    let second_server = thread::spawn(move || {
        let (mut stream, _) = second_listener
            .accept()
            .expect("connection should be accepted");
        let mut hello = [0_u8; 12];
        std::io::Read::read_exact(&mut stream, &mut hello).expect("hello should arrive");
        second_seen_tx.send(()).expect("hello signal should send");
        second_release_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("hello release should arrive");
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
                0,
            ],
        )
        .expect("hello response should send");
        let mut byte = [0_u8; 1];
        let _ = std::io::Read::read(&mut stream, &mut byte);
    });

    let runtime = NetworkRuntime::new();
    let first_runtime = runtime.clone();
    let first_url = ServerUrl::parse(&format!("zydn://{first_address}")).expect("URL should parse");
    let first_acquire_url = first_url.clone();
    let first_acquire =
        thread::spawn(move || first_runtime.acquire_with_setup(&first_acquire_url, |_| {}));
    let second_runtime = runtime.clone();
    let second_url =
        ServerUrl::parse(&format!("zydn://{second_address}")).expect("URL should parse");
    let second_acquire_url = second_url.clone();
    let second_acquire =
        thread::spawn(move || second_runtime.acquire_with_setup(&second_acquire_url, |_| {}));

    first_seen_rx
        .recv_timeout(Duration::from_secs(1))
        .expect("first endpoint should start connecting");
    second_seen_rx
        .recv_timeout(Duration::from_secs(1))
        .expect("second endpoint should connect independently");
    first_release_tx.send(()).expect("release should send");
    second_release_tx.send(()).expect("release should send");
    let first_acquired = first_acquire
        .join()
        .expect("first acquire should join")
        .expect("first acquire should succeed");
    let second_acquired = second_acquire
        .join()
        .expect("second acquire should join")
        .expect("second acquire should succeed");

    assert!(!Arc::ptr_eq(
        &first_acquired.connection,
        &second_acquired.connection
    ));
    assert_eq!(runtime.connection_counts(), (2, 2));
    drop(first_acquired);
    drop(second_acquired);
    runtime.close_all();
    first_server.join().expect("server should join");
    second_server.join().expect("server should join");
}

#[test]
fn endpoint_generation_allocator_is_monotonic() {
    let entry = Arc::new(EndpointEntry {
        state: Mutex::new(EndpointState::Empty),
        changed: Condvar::new(),
        next_generation: Mutex::new(0),
        attempts: Mutex::new(EndpointAttemptTracker::default()),
        active_acquires: AtomicUsize::new(0),
    });
    assert_eq!(allocate_generation(&entry).get(), 1);
    assert_eq!(allocate_generation(&entry).get(), 2);
}

#[test]
fn endpoint_attempt_tracker_keeps_a_failed_round_distinct_from_its_successor() {
    let mut attempts = EndpointAttemptTracker::default();
    let first = attempts.begin(1);
    attempts.complete(1, false);
    let second = attempts.begin(2);

    assert_eq!(first, 1);
    assert_eq!(second, 2);
    assert_eq!(attempts.active, Some(second));
    assert_eq!(attempts.last_failed, Some(first));
    assert!(attempts.observed_attempt_failed(first));
    assert!(!attempts.observed_attempt_failed(second));
}

#[test]
fn endpoint_attempt_tracker_does_not_fail_a_successful_round_when_next_round_starts() {
    let mut attempts = EndpointAttemptTracker::default();
    let first = attempts.begin(1);
    attempts.complete(1, true);
    let second = attempts.begin(2);

    assert!(!attempts.observed_attempt_failed(first));
    assert!(!attempts.observed_attempt_failed(second));
}

#[test]
fn endpoint_attempt_tracker_ignores_late_callbacks_from_an_old_generation() {
    let mut attempts = EndpointAttemptTracker::default();
    let first = attempts.begin(1);
    let second = attempts.begin(2);

    attempts.complete(1, false);
    assert_eq!(attempts.active, Some(second));
    assert!(!attempts.observed_attempt_failed(second));

    attempts.complete(2, true);
    assert!(!attempts.observed_attempt_failed(first));
    assert!(!attempts.observed_attempt_failed(second));
}

#[test]
fn matrix_session_is_removed_when_runtime_unregisters_it() {
    let runtime = NetworkRuntime::new();
    let id = LogicalSessionId::new(7);
    let endpoint = EndpointKey::from_canonical("zydn://example.test:9736".to_owned());
    runtime
        .inner
        .matrix
        .lock()
        .expect("matrix should not be poisoned")
        .register_session(id, endpoint, ReconnectPolicy::Auto)
        .expect("session should register");
    runtime.unregister_session(id);
    assert!(runtime.session_snapshot(id).is_none());
}

#[test]
fn idle_endpoint_release_removes_transport_and_matrix_state() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        expect_client_hello(&mut stream);
        let mut byte = [0_u8; 1];
        let _ = std::io::Read::read(&mut stream, &mut byte);
    });

    let runtime = NetworkRuntime::new();
    let url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let endpoint = EndpointKey::new(&url);
    runtime
        .acquire_with_setup(&url, |_| {})
        .expect("endpoint should connect");

    assert_eq!(runtime.connection_counts(), (1, 1));
    assert!(runtime.endpoint_snapshot(&endpoint).is_some());
    assert!(runtime.release_endpoint_if_idle(&endpoint));
    assert_eq!(runtime.connection_counts(), (0, 0));
    assert!(runtime.endpoint_snapshot(&endpoint).is_none());

    server.join().expect("server should join");
}

#[test]
fn active_endpoint_acquire_prevents_idle_release() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        expect_client_hello(&mut stream);
        let mut byte = [0_u8; 1];
        let _ = std::io::Read::read(&mut stream, &mut byte);
    });

    let runtime = NetworkRuntime::new();
    let url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let endpoint = EndpointKey::new(&url);
    let acquired = runtime
        .acquire_with_setup(&url, |_| {})
        .expect("endpoint should connect");

    assert!(!runtime.release_endpoint_if_idle(&endpoint));
    drop(acquired);
    assert!(runtime.release_endpoint_if_idle(&endpoint));

    server.join().expect("server should join");
}

#[test]
fn removing_last_session_keeps_online_endpoint_for_transport_reuse() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener
        .local_addr()
        .expect("listener address should exist");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("connection should be accepted");
        expect_client_hello(&mut stream);
        let mut byte = [0_u8; 1];
        let _ = std::io::Read::read(&mut stream, &mut byte);
    });

    let runtime = NetworkRuntime::new();
    let server_url = ServerUrl::parse(&format!("zydn://{address}")).expect("URL should parse");
    let endpoint = EndpointKey::new(&server_url);
    let acquired = runtime
        .acquire_with_setup(&server_url, |_| {})
        .expect("endpoint should connect");
    let generation = acquired.generation;

    runtime
        .register_matrix_session(LogicalSessionId::new(81), &endpoint, ReconnectPolicy::Auto)
        .expect("first matrix session should register");
    runtime.remove_matrix_session(LogicalSessionId::new(81));

    assert_eq!(
        runtime
            .endpoint_snapshot(&endpoint)
            .expect("endpoint should remain in the matrix")
            .phase,
        EndpointPhase::Online(generation)
    );

    runtime
        .register_matrix_session(LogicalSessionId::new(82), &endpoint, ReconnectPolicy::Auto)
        .expect("reused matrix session should register");
    runtime
        .bind_matrix_session(LogicalSessionId::new(82), generation, 9001)
        .expect("reused endpoint should accept the new session binding");

    runtime.remove_matrix_session(LogicalSessionId::new(82));
    drop(acquired);
    assert!(runtime.release_endpoint_if_idle(&endpoint));
    server.join().expect("server should join");
}
