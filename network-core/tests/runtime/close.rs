use super::*;

#[test]
fn close_interrupts_blocked_read_and_blocked_control() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(fixed_request(&gateway, 3, codec.clone()))
        .unwrap();
    gateway.set_hold_reads(true);
    let reader = {
        let session = session.clone();
        thread::spawn(move || {
            let mut buffer = vec![0u8; 64];
            session.read_at(0, &mut buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || {
        let snapshot = session.diagnostic_snapshot();
        snapshot.connection.pending_request_count >= 1
            && snapshot.connection.oldest_request_operation == 0x10
    }));
    session.close().unwrap();
    assert!(reader.join().unwrap().is_err());
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Closed);
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(session_id, reason)| *session_id == 1 && *reason == 5)
    }));
    gateway.set_hold_reads(false);

    let session = runtime
        .open_session(fixed_request(&gateway, 4, codec.clone()))
        .unwrap();
    gateway.set_hold_renegotiate(true);
    let refresher = {
        let session = session.clone();
        thread::spawn(move || session.refresh_compact())
    };
    assert!(wait_until(Duration::from_secs(2), || {
        let snapshot = session.diagnostic_snapshot();
        snapshot.connection.pending_request_count >= 1
            && snapshot.connection.oldest_request_operation == 0x09
    }));
    let started = Instant::now();
    session.close().unwrap();
    assert!(started.elapsed() < Duration::from_secs(1));
    assert!(refresher.join().unwrap().is_err());
    gateway.set_hold_renegotiate(false);
    runtime.close_all();
}

#[test]
fn close_during_restore_closes_new_wire_session() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(16), codec))
        .unwrap();
    gateway.set_hold_describe(true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_count() >= 2
            && gateway.describe_count() >= 2
            && session.diagnostic_snapshot().wire_session_id == Some(2)
    }));
    session.close().unwrap();
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(session_id, reason)| *session_id == 2 && *reason == 5)
    }));
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Closed);
    assert!(wait_until(Duration::from_secs(2), || {
        runtime.endpoint_count() == 0
    }));
    runtime.close_all();
}

#[test]
fn close_all_during_open_cancels_hard_without_close_notice() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    gateway.set_hold_describe(true);
    let opener = {
        let runtime = runtime.clone();
        let request = gateway.open_request(
            LogicalSessionId::new(17),
            Arc::new(TestCodec::new(vec![0, 1])),
        );
        thread::spawn(move || runtime.open_session(request))
    };
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_count() == 1 && gateway.describe_count() == 1
    }));
    let started = Instant::now();
    runtime.close_all();
    assert!(started.elapsed() < Duration::from_secs(1));
    assert!(opener.join().unwrap().is_err());
    thread::sleep(Duration::from_millis(50));
    assert!(gateway.close_notice_reasons().is_empty());
    assert_eq!(runtime.endpoint_count(), 0);
    assert_eq!(runtime.connection_count(), 0);
}

#[test]
fn close_all_is_hard_fast_and_concurrent_callers_wait() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        1024 * 1024,
        false,
    ))
    .unwrap();
    let (runtime, write_pause) =
        network_core::test_support::test_runtime_with_small_queues_and_pause(4, 2, 1);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let first = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(301), codec.clone()))
        .unwrap();
    let second = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(302), codec))
        .unwrap();
    let blocking_codec = Arc::new(BlockingDecodeCodec::new(vec![0, 1]));
    blocking_codec.block();
    let blocked_session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(303), blocking_codec.clone()))
        .unwrap();
    let reader = {
        let session = blocked_session.clone();
        thread::spawn(move || {
            let mut buffer = vec![0u8; 131_072];
            session.read_at(0, &mut buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || blocking_codec.entered()));
    write_pause.store(true, Ordering::Release);

    let first_close = {
        let runtime = runtime.clone();
        thread::spawn(move || runtime.close_all())
    };
    thread::sleep(Duration::from_millis(50));
    assert!(runtime.acquire_endpoint(gateway.server_url()).is_err());
    assert!(
        runtime
            .open_session(gateway.open_request(
                LogicalSessionId::new(305),
                Arc::new(TestCodec::new(vec![0, 1])),
            ))
            .is_err()
    );
    let second_close = {
        let runtime = runtime.clone();
        thread::spawn(move || runtime.close_all())
    };
    thread::sleep(Duration::from_millis(80));
    assert!(!first_close.is_finished());
    assert!(!second_close.is_finished());

    blocking_codec.release();
    first_close.join().unwrap();
    second_close.join().unwrap();
    let _ = reader.join().unwrap();
    assert_eq!(first.status().lifecycle, SessionLifecycleState::Closed);
    assert_eq!(second.status().lifecycle, SessionLifecycleState::Closed);
    assert!(gateway.close_notice_reasons().is_empty());
    assert_eq!(runtime.endpoint_count(), 0);
    assert_eq!(runtime.connection_count(), 0);
    runtime.close_all();
    assert_eq!(runtime.endpoint_count(), 0);
    write_pause.store(false, Ordering::Release);
}

#[test]
fn close_all_with_blocked_write_queue_is_fast_and_silent() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        16 * 1024 * 1024,
        false,
    ))
    .unwrap();
    let (runtime, write_pause) =
        network_core::test_support::test_runtime_with_small_queues_and_pause(4, 2, 1);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(304), codec))
        .unwrap();
    write_pause.store(true, Ordering::Release);
    let data = vec![0x5Au8; 2 * 1024 * 1024];
    let writer = {
        let session = session.clone();
        thread::spawn(move || session.write_at(0, &data))
    };
    assert!(wait_until(Duration::from_secs(2), || {
        session
            .diagnostic_snapshot()
            .connection
            .pending_request_count
            >= 1
    }));
    let started = Instant::now();
    runtime.close_all();
    assert!(started.elapsed() < Duration::from_millis(800));
    assert!(writer.join().unwrap().is_err());
    assert!(gateway.close_notice_reasons().is_empty());
    assert_eq!(runtime.endpoint_count(), 0);
    assert_eq!(runtime.connection_count(), 0);
    write_pause.store(false, Ordering::Release);
}

#[test]
fn normal_close_keeps_connection_until_last_session_leaves() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        1024 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let first = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(310), codec.clone()))
        .unwrap();
    let second = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(311), codec))
        .unwrap();
    first.close().unwrap();
    first.close().unwrap();
    assert_eq!(runtime.endpoint_count(), 1);
    assert_eq!(runtime.connection_count(), 1);
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(_, reason)| *reason == 5)
    }));
    let payload = vec![0x3Au8; 1024];
    second.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    second.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    second.close().unwrap();
    second.close().unwrap();
    assert!(wait_until(Duration::from_secs(2), || {
        runtime.endpoint_count() == 0 && runtime.connection_count() == 0
    }));
}

#[test]
fn close_all_cancels_inflight_bootstrap_and_waits() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime_with_timings(
        Duration::from_secs(5),
        Duration::from_secs(15),
        Duration::from_secs(5),
        Duration::from_millis(20),
    );
    gateway.set_hold_hello_response(true);
    let opener = {
        let runtime = runtime.clone();
        let request = gateway.open_request(
            LogicalSessionId::new(690),
            Arc::new(TestCodec::new(vec![0, 1])),
        );
        thread::spawn(move || runtime.open_session(request))
    };
    thread::sleep(Duration::from_millis(80));
    let started = Instant::now();
    runtime.close_all();
    assert!(started.elapsed() < Duration::from_secs(1));
    assert!(opener.join().unwrap().is_err());
    assert_eq!(runtime.endpoint_count(), 0);
    assert_eq!(runtime.connection_count(), 0);
    gateway.set_hold_hello_response(false);
}
