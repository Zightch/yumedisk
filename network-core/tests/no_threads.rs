#![cfg(feature = "test-support")]

use std::sync::Arc;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use network_core::LogicalSessionId;
use network_core::ReconnectPolicy;
use network_core::SessionLifecycleState;
use network_core::test_support::MockGateway;
use network_core::test_support::MockGatewayConfig;
use network_core::test_support::TestCodec;
use network_core::test_support::active_runtime_thread_count;
use network_core::test_support::test_runtime;

fn wait_for<F: FnMut() -> bool>(timeout: Duration, mut condition: F, message: &str) {
    let deadline = Instant::now() + timeout;
    while !condition() {
        assert!(
            Instant::now() < deadline,
            "{message}; active_threads={}",
            active_runtime_thread_count()
        );
        thread::sleep(Duration::from_millis(5));
    }
}

#[test]
fn runtime_threads_are_reused_reaped_and_cleaned_up() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        1024 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));

    // Repeated endpoint generations must not accumulate old connection threads.
    let reconnect_session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(30), codec.clone()))
        .unwrap();
    for expected_opens in 2..=5 {
        gateway.drop_connections();
        wait_for(
            Duration::from_secs(3),
            || {
                gateway.open_count() >= expected_opens
                    && reconnect_session.status().lifecycle == SessionLifecycleState::Ready
                    && runtime.endpoint_count() == 1
                    && runtime.connection_count() == 1
            },
            "reconnect did not settle",
        );
        wait_for(
            Duration::from_secs(2),
            || active_runtime_thread_count() == 2,
            "old connection or recovery threads remained",
        );
    }
    reconnect_session.close().unwrap();
    wait_for(
        Duration::from_secs(3),
        || runtime.endpoint_count() == 0 && active_runtime_thread_count() == 0,
        "reconnect cleanup left threads",
    );

    // Persistent per-session workers: repeated large I/O must reuse threads.
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(32), codec.clone()))
        .unwrap();
    let data: Vec<u8> = (0..200_000)
        .map(|index| ((index * 13 + 7) % 251) as u8)
        .collect();
    let mut observed_after_first = 0usize;
    for round in 0..5 {
        session.write_at(0, &data).unwrap();
        let mut buffer = vec![0u8; data.len()];
        session.read_at(0, &mut buffer).unwrap();
        assert_eq!(buffer, data);
        let active = active_runtime_thread_count();
        assert!(active <= 2 + 8, "worker cap exceeded: {active}");
        if round == 0 {
            observed_after_first = active;
        } else {
            assert!(
                active <= observed_after_first,
                "repeated large I/O grew threads: first={observed_after_first} now={active}"
            );
        }
    }
    session.close().unwrap();
    wait_for(
        Duration::from_secs(3),
        || runtime.endpoint_count() == 0 && active_runtime_thread_count() == 0,
        "worker pool cleanup left threads",
    );

    // Lease keeps endpoint alive after close; lease release reaps it.
    let lease_session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(33), codec.clone()))
        .unwrap();
    let lease = runtime.acquire_endpoint(gateway.server_url()).unwrap();
    lease_session.close().unwrap();
    assert_eq!(runtime.endpoint_count(), 1);
    drop(lease);
    wait_for(
        Duration::from_secs(3),
        || runtime.endpoint_count() == 0 && active_runtime_thread_count() == 0,
        "idle endpoint was not reclaimed",
    );

    // Terminal cleanup triggered by connection loss joins the connection threads.
    let mut fixed = gateway.open_request(LogicalSessionId::new(31), codec);
    fixed.reconnect = ReconnectPolicy::Disabled;
    let fixed = runtime.open_session(fixed).unwrap();
    gateway.drop_connections();
    wait_for(
        Duration::from_secs(3),
        || {
            fixed.status().lifecycle == SessionLifecycleState::Terminal
                && runtime.endpoint_count() == 0
                && active_runtime_thread_count() == 0
        },
        "terminal cleanup left threads",
    );
    runtime.close_all();
}
