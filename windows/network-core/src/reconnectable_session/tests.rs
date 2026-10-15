//! Unit tests for the gateway runtime and reconnectable session.

use super::GatewayConnection;
use super::GatewayRuntime;
use super::RECONNECT_STATE_ONLINE;
use super::RECONNECT_STATE_TERMINAL;
use crate::error::NetworkClientError;
use crate::hello_client::expect_client_hello;
use crate::protocol_client::ProtocolClientError;
use std::net::TcpListener;
use std::sync::Arc;
use std::sync::Barrier;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

#[test]
fn gateway_runtime_serializes_control_operations() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    let runtime = GatewayRuntime::new(connection);
    let barrier = Arc::new(Barrier::new(3));
    let active = Arc::new(AtomicUsize::new(0));
    let maximum = Arc::new(AtomicUsize::new(0));
    let mut workers = Vec::new();

    for _ in 0..2 {
        let barrier = Arc::clone(&barrier);
        let active = Arc::clone(&active);
        let maximum = Arc::clone(&maximum);
        let runtime = runtime.clone();
        workers.push(thread::spawn(move || {
            barrier.wait();
            runtime.run_control(|| {
                let current = active.fetch_add(1, Ordering::AcqRel) + 1;
                maximum.fetch_max(current, Ordering::AcqRel);
                thread::sleep(Duration::from_millis(20));
                active.fetch_sub(1, Ordering::AcqRel);
            });
        }));
    }

    barrier.wait();
    for worker in workers {
        worker.join().expect("control worker should join");
    }
    assert_eq!(maximum.load(Ordering::Acquire), 1);
    runtime.close();
}

#[test]
fn gateway_runtime_reuses_one_logical_session_coordinator() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    let runtime = GatewayRuntime::new(connection);

    let first = runtime.ensure_reconnect_coordinator();
    let second = runtime.ensure_reconnect_coordinator();

    assert!(Arc::ptr_eq(&first, &second));
    runtime.close();
}

#[test]
fn stale_generation_reconnect_request_does_not_restart_current_connection() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    let runtime = GatewayRuntime::new(connection);

    runtime.request_reconnect(2);

    let snapshot = runtime.runtime_snapshot();
    assert_eq!(snapshot.phase, RECONNECT_STATE_ONLINE);
    assert_eq!(snapshot.generation, 1);
    assert_eq!(snapshot.attempt_count, 0);
    runtime.close();
}

#[test]
fn protocol_disconnect_marks_runtime_terminal_instead_of_reconnecting() {
    let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
    let runtime = GatewayRuntime::new(connection);

    runtime.connection_failed(
        1,
        NetworkClientError::Protocol(ProtocolClientError::InvalidBody("probe")),
    );

    let snapshot = runtime.runtime_snapshot();
    assert_eq!(snapshot.phase, RECONNECT_STATE_TERMINAL);
    assert_eq!(snapshot.attempt_count, 0);
    runtime.close();
}

#[test]
fn wait_for_connection_is_woken_when_replacement_is_published() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let server_url = format!(
        "zydn://{}",
        listener
            .local_addr()
            .expect("listener address should exist")
    );
    let stop = Arc::new(AtomicBool::new(false));
    let server_stop = Arc::clone(&stop);
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("replacement should connect");
        expect_client_hello(&mut stream);
        while !server_stop.load(Ordering::Acquire) {
            thread::sleep(Duration::from_millis(1));
        }
    });

    let initial = GatewayConnection::new_test_plaintext(&server_url);
    let runtime = GatewayRuntime::new(initial);
    let waiter_runtime = runtime.clone();
    let waiter = thread::spawn(move || waiter_runtime.wait_for_connection(Duration::from_secs(1)));
    thread::sleep(Duration::from_millis(20));

    let replacement = GatewayConnection::new_test_plaintext(&server_url);
    runtime
        .connect_replacement(replacement.clone(), 2)
        .expect("replacement connection should publish");

    let connected = waiter
        .join()
        .expect("connection waiter should join")
        .expect("connection waiter should be woken");
    assert!(Arc::ptr_eq(&connected, &replacement));

    runtime.close();
    stop.store(true, Ordering::Release);
    server.join().expect("server should join");
}
