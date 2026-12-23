use super::*;

#[test]
fn endpoint_reuse_lease_and_reclaim() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        1024 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1, 2, 3]));
    let first = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(1), codec.clone()))
        .unwrap();
    let second = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(2), codec))
        .unwrap();
    assert_eq!(runtime.endpoint_count(), 1);
    assert_eq!(runtime.connection_count(), 1);
    assert_eq!(gateway.open_count(), 2);

    let lease = runtime.acquire_endpoint(gateway.server_url()).unwrap();
    first.close().unwrap();
    second.close().unwrap();
    assert_eq!(runtime.endpoint_count(), 1);
    assert_eq!(runtime.connection_count(), 1);
    drop(lease);
    assert!(wait_until(Duration::from_secs(2), || {
        runtime.endpoint_count() == 0 && runtime.connection_count() == 0
    }));

    let lease = runtime.acquire_endpoint(gateway.server_url()).unwrap();
    assert_eq!(runtime.connection_count(), 1);
    drop(lease);
    assert!(wait_until(Duration::from_secs(2), || {
        runtime.endpoint_count() == 0 && runtime.connection_count() == 0
    }));
    runtime.close_all();
}

#[test]
fn gateway_shutdown_and_disconnect_create_new_generations() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        256 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(11), codec))
        .unwrap();
    let first_wire = gateway.last_wire_session_id().unwrap();
    gateway.send_close_notice(first_wire, SessionCloseReason::GatewayShutdown);
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_count() >= 2
            && session.status().lifecycle == SessionLifecycleState::Ready
            && session.diagnostic_snapshot().reconnect_generation >= 2
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(event, NetworkRuntimeEvent::ConnectionDisconnected { .. })
        }) >= 1
    }));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::RemoteSessionClosed {
                reason: SessionCloseReason::GatewayShutdown,
                ..
            }
        )),
        1
    );
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);
    let payload = vec![0x77u8; 8192];
    session.write_at(4096, &payload).unwrap();
    let mut buffer = vec![0u8; payload.len()];
    session.read_at(4096, &mut buffer).unwrap();
    assert_eq!(buffer, payload);

    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_count() >= 3
            && session.status().lifecycle == SessionLifecycleState::Ready
            && session.diagnostic_snapshot().reconnect_generation >= 3
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(event, NetworkRuntimeEvent::ConnectionDisconnected { .. })
        }) >= 2
    }));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    let mut buffer2 = vec![0u8; 1024];
    session.read_at(4096, &mut buffer2).unwrap();
    assert_eq!(&buffer2[..], &payload[..1024]);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn fixed_disconnect_terminates_with_transport_error() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(fixed_request(&gateway, 12, codec))
        .unwrap();
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        session.status().lifecycle == SessionLifecycleState::Terminal
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(
                event,
                NetworkRuntimeEvent::SessionTerminal {
                    error: NetworkClientError::Transport(_),
                    ..
                }
            )
        }) == 1
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        runtime.endpoint_count() == 0 && runtime.connection_count() == 0
    }));
    let snapshot = session.diagnostic_snapshot();
    assert!(snapshot.terminal);
    assert_eq!(snapshot.terminal_error_kind, 12);
    assert!(!snapshot.connection_alive);
    let mut buffer = [0u8; 8];
    assert!(session.read_at(0, &mut buffer).is_err());
    runtime.close_all();
}

#[test]
fn heartbeat_timeout_terminates_fixed_and_recovers_auto() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime_with_timings(
        Duration::from_millis(30),
        Duration::from_millis(120),
        Duration::from_secs(2),
        Duration::from_millis(10),
    );
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(fixed_request(&gateway, 14, codec.clone()))
        .unwrap();
    gateway.set_respond_heartbeat(false);
    assert!(wait_until(Duration::from_secs(3), || {
        session.status().lifecycle == SessionLifecycleState::Terminal
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(
                event,
                NetworkRuntimeEvent::ConnectionDisconnected {
                    diagnostic,
                    ..
                } if diagnostic.reason.code() == 2
            )
        }) >= 1
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        runtime.endpoint_count() == 0
    }));

    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(15), codec))
        .unwrap();
    assert!(wait_until(Duration::from_secs(3), || {
        event_count(&events, |event| {
            matches!(
                event,
                NetworkRuntimeEvent::ConnectionDisconnected {
                    diagnostic,
                    ..
                } if diagnostic.reason.code() == 2
            )
        }) >= 2
    }));
    gateway.set_respond_heartbeat(true);
    assert!(wait_until(Duration::from_secs(4), || {
        gateway.open_count() >= 3 && auto.status().lifecycle == SessionLifecycleState::Ready
    }));
    let payload = vec![0x44u8; 2048];
    auto.write_at(0, &payload).unwrap();
    let mut buffer = vec![0u8; payload.len()];
    auto.read_at(0, &mut buffer).unwrap();
    assert_eq!(buffer, payload);
    auto.close().unwrap();
    runtime.close_all();
}

#[test]
fn successful_heartbeats_keep_connection_alive() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime_with_timings(
        Duration::from_millis(25),
        Duration::from_millis(150),
        Duration::from_secs(2),
        Duration::from_millis(10),
    );
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(40), codec))
        .unwrap();
    thread::sleep(Duration::from_millis(180));
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::ConnectionDisconnected { .. }
        )),
        0
    );
    let snapshot = session.diagnostic_snapshot();
    assert!(snapshot.connection.last_heartbeat_response_age_micros > 0);
    let payload = vec![0x12u8; 1024];
    session.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn heartbeat_non_ok_or_invalid_body_is_fatal_and_stops_auto_recovery() {
    for (status, body) in [(Some(0x1002u16), None), (None, Some(vec![1u8]))] {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false))
                .unwrap();
        let runtime = test_runtime_with_timings(
            Duration::from_millis(25),
            Duration::from_millis(150),
            Duration::from_secs(2),
            Duration::from_millis(30),
        );
        let (events, handler) = collect_events();
        runtime.set_event_handler(handler);
        let codec = Arc::new(TestCodec::new(vec![0, 1]));
        let fixed = runtime
            .open_session(fixed_request(&gateway, 350, codec.clone()))
            .unwrap();
        let auto = runtime
            .open_session(gateway.open_request(LogicalSessionId::new(351), codec))
            .unwrap();
        assert_eq!(gateway.open_count(), 2);
        gateway.set_heartbeat_status(status);
        gateway.set_heartbeat_body(body);
        assert!(wait_until(Duration::from_secs(3), || {
            fixed.status().lifecycle == SessionLifecycleState::Terminal
                && auto.status().lifecycle == SessionLifecycleState::Terminal
        }));
        assert!(wait_until(Duration::from_secs(2), || {
            event_count(&events, |event| {
                matches!(
                    event,
                    NetworkRuntimeEvent::ConnectionDisconnected { diagnostic, .. }
                        if diagnostic.reason.code() == 3
                )
            }) >= 1
        }));
        assert!(wait_until(Duration::from_secs(2), || {
            event_count(&events, |event| {
                matches!(
                    event,
                    NetworkRuntimeEvent::SessionTerminal {
                        error: NetworkClientError::Protocol(_),
                        ..
                    }
                )
            }) == 2
        }));
        thread::sleep(Duration::from_millis(250));
        assert_eq!(
            gateway.open_count(),
            2,
            "fatal connection must not auto reconnect"
        );
        gateway.set_heartbeat_status(None);
        gateway.set_heartbeat_body(None);
        let reopened = runtime
            .open_session(fixed_request(
                &gateway,
                352,
                Arc::new(TestCodec::new(vec![0, 1])),
            ))
            .unwrap();
        assert_eq!(reopened.status().lifecycle, SessionLifecycleState::Ready);
        assert_eq!(gateway.open_count(), 3);
        reopened.close().unwrap();
        runtime.close_all();
    }
}

#[test]
fn bootstrap_fatal_terminates_waiting_auto_and_blocks_auto_recovery() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(360), codec.clone()))
        .unwrap();
    assert_eq!(gateway.open_count(), 1);
    gateway.set_bad_hello_response(true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        auto.status().lifecycle == SessionLifecycleState::Terminal
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(
                event,
                NetworkRuntimeEvent::SessionTerminal {
                    error: NetworkClientError::Protocol(_),
                    ..
                }
            )
        }) == 1
    }));
    assert!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::ConnectionDisconnected { diagnostic, .. }
                if diagnostic.reason.code() == 3
        )) >= 1
    );
    gateway.set_bad_hello_response(false);
    thread::sleep(Duration::from_millis(300));
    assert_eq!(auto.status().lifecycle, SessionLifecycleState::Terminal);
    assert_eq!(gateway.open_count(), 1);
    let reopened = runtime
        .open_session(fixed_request(&gateway, 361, codec))
        .unwrap();
    assert_eq!(reopened.status().lifecycle, SessionLifecycleState::Ready);
    assert_eq!(gateway.open_count(), 2);
    reopened.close().unwrap();
    runtime.close_all();
}

#[test]
fn hello_timeout_is_retryable_and_auto_keeps_reconnecting() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime_with_timings(
        Duration::from_secs(5),
        Duration::from_secs(15),
        Duration::from_millis(120),
        Duration::from_millis(20),
    );
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(365), codec))
        .unwrap();
    gateway.set_hold_hello_response(true);
    gateway.drop_connections();
    thread::sleep(Duration::from_millis(300));
    assert_ne!(auto.status().lifecycle, SessionLifecycleState::Terminal);
    assert_eq!(
        auto.status().lifecycle,
        SessionLifecycleState::WaitingBinding
    );
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    gateway.set_hold_hello_response(false);
    assert!(wait_until(Duration::from_secs(4), || {
        auto.status().lifecycle == SessionLifecycleState::Ready && gateway.open_count() >= 2
    }));
    auto.close().unwrap();
    runtime.close_all();
}

#[test]
fn concurrent_lease_and_close_does_not_leak_endpoint() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    for round in 0..12u64 {
        let session = runtime
            .open_session(gateway.open_request(LogicalSessionId::new(700 + round), codec.clone()))
            .unwrap();
        let url = gateway.server_url().clone();
        let acquirer = {
            let runtime = runtime.clone();
            thread::spawn(move || {
                let lease = runtime.acquire_endpoint(&url).unwrap();
                thread::sleep(Duration::from_millis(2));
                drop(lease);
            })
        };
        if round % 3 == 0 {
            thread::sleep(Duration::from_millis(1));
        }
        session.close().unwrap();
        acquirer.join().unwrap();
    }
    assert!(wait_until(Duration::from_secs(3), || {
        runtime.endpoint_count() == 0 && runtime.connection_count() == 0
    }));
    runtime.close_all();
}

#[test]
fn ensure_connected_waits_for_pending_connection_loss_callback() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let (runtime, pause) = network_core::test_support::test_runtime_with_loss_callback_pause();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let fixed = runtime
        .open_session(fixed_request(&gateway, 830, codec.clone()))
        .unwrap();
    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(831), codec.clone()))
        .unwrap();
    assert_eq!(gateway.open_count(), 2);
    pause.store(true, Ordering::Release);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(2), || {
        !fixed.diagnostic_snapshot().connection_alive
            && fixed.status().lifecycle == SessionLifecycleState::Ready
    }));
    assert_eq!(auto.status().lifecycle, SessionLifecycleState::Ready);

    let opener = {
        let runtime = runtime.clone();
        let request = fixed_request(&gateway, 832, codec);
        thread::spawn(move || runtime.open_session(request))
    };
    thread::sleep(Duration::from_millis(100));
    pause.store(false, Ordering::Release);
    let reopened = opener.join().unwrap().unwrap();
    assert_eq!(reopened.status().lifecycle, SessionLifecycleState::Ready);
    assert!(wait_until(Duration::from_secs(3), || {
        fixed.status().lifecycle == SessionLifecycleState::Terminal
            && auto.status().lifecycle == SessionLifecycleState::Ready
            && event_count(&events, |event| {
                matches!(event, NetworkRuntimeEvent::ConnectionDisconnected { .. })
            }) >= 1
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(
                event,
                NetworkRuntimeEvent::SessionTerminal {
                    error: NetworkClientError::Transport(_),
                    ..
                }
            )
        }) == 1
    }));
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_count() >= 4
    }));
    let payload = vec![0x6Bu8; 1024];
    auto.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    auto.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    reopened.close().unwrap();
    auto.close().unwrap();
    runtime.close_all();
}
