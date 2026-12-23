use super::*;

#[test]
fn invalid_advertised_versions_and_selected_version_are_rejected() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();

    let bad_codec = Arc::new(TestCodec::new(vec![1, 2]));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(1), bad_codec))
        .unwrap_err();
    assert!(matches!(error, NetworkClientError::Protocol(_)));
    assert_eq!(runtime.endpoint_count(), 0);

    let duplicate_codec = Arc::new(TestCodec::new(vec![0, 1, 1]));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(2), duplicate_codec))
        .unwrap_err();
    assert!(matches!(error, NetworkClientError::Protocol(_)));

    let mut too_many = vec![0u16];
    for version in 1..=64u16 {
        too_many.push(version);
    }
    let many_codec = Arc::new(TestCodec::new(too_many));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(3), many_codec))
        .unwrap_err();
    assert!(matches!(error, NetworkClientError::Protocol(_)));

    gateway.set_server_versions(vec![0, 2]);
    gateway.set_selected_version_override(Some(2));
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(4), codec))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::CompressionVersionMismatch);
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(_, reason)| *reason == 6)
    }));

    gateway.set_selected_version_override(None);
    gateway.set_server_versions(vec![1, 2]);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(5), codec))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::CompressionVersionMismatch);
    runtime.close_all();
}

#[test]
fn auth_and_open_errors_map_to_stable_categories_and_cleanup() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));

    gateway.set_auth_start_status(Some(0x1101));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(1), codec.clone()))
        .unwrap_err();
    assert!(matches!(
        error,
        NetworkClientError::UnauthorizedDisk { ref disk_id } if disk_id == "ABCDEFGHIJKLMNOP"
    ));
    assert_eq!(runtime.endpoint_count(), 0);

    gateway.set_auth_start_status(None);
    gateway.set_auth_finish_status(Some(0x1101));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(2), codec.clone()))
        .unwrap_err();
    assert!(matches!(error, NetworkClientError::UnauthorizedDisk { .. }));
    assert!(wait_until(Duration::from_secs(2), || runtime
        .endpoint_count()
        == 0));

    gateway.set_auth_finish_status(None);
    gateway.set_auth_start_status(Some(0x1102));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(30), codec.clone()))
        .unwrap_err();
    assert!(matches!(error, NetworkClientError::Protocol(_)));
    gateway.set_auth_start_status(Some(0x1004));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(31), codec.clone()))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::InvalidState("auth_start"));
    gateway.set_auth_start_status(None);
    gateway.set_auth_finish_status(Some(0x1004));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(32), codec.clone()))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::InvalidState("auth_finish"));
    gateway.set_auth_finish_status(None);

    gateway.set_open_status(Some(0x1202));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(3), codec.clone()))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::OpenRejected);
    assert!(wait_until(Duration::from_secs(2), || runtime
        .endpoint_count()
        == 0));

    gateway.set_open_status(Some(0x1104));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(33), codec.clone()))
        .unwrap_err();
    assert!(matches!(
        error,
        NetworkClientError::UnauthorizedDisk { ref disk_id } if disk_id == "ABCDEFGHIJKLMNOP"
    ));
    gateway.set_open_status(Some(0x1105));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(34), codec.clone()))
        .unwrap_err();
    assert!(matches!(error, NetworkClientError::UnauthorizedDisk { .. }));
    gateway.set_open_status(Some(0x1203));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(35), codec.clone()))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::CompressionVersionMismatch);
    gateway.set_open_status(Some(0x1004));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(36), codec.clone()))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::InvalidState("session_open"));
    gateway.set_open_status(Some(0x1201));
    let error = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(37), codec.clone()))
        .unwrap_err();
    assert_eq!(error, NetworkClientError::SessionUnavailable);

    gateway.set_open_status(None);
    let error = network_core::AuthCredentials::from_claim_code("short").unwrap_err();
    assert!(matches!(
        error,
        NetworkClientError::InvalidArgument("claim_code")
    ));
    runtime.close_all();
}

#[test]
fn control_transaction_timeouts_are_bounded() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime =
        network_core::test_support::test_runtime_with_control_timeout(Duration::from_millis(120));
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(fixed_request(&gateway, 22, codec.clone()))
        .unwrap();
    gateway.set_hold_renegotiate(true);
    let started = Instant::now();
    let error = session.refresh_compact().unwrap_err();
    assert!(matches!(error, NetworkClientError::Protocol(_)));
    assert!(started.elapsed() >= Duration::from_millis(100));
    assert!(started.elapsed() < Duration::from_secs(2));
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Terminal);
    gateway.set_hold_renegotiate(false);

    let session = runtime
        .open_session(fixed_request(&gateway, 23, codec))
        .unwrap();
    gateway.set_hold_resume(true);
    let started = Instant::now();
    let error = session.refresh_compact().unwrap_err();
    assert!(matches!(error, NetworkClientError::Protocol(_)));
    assert!(started.elapsed() >= Duration::from_millis(100));
    assert!(started.elapsed() < Duration::from_secs(2));
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Terminal);
    gateway.set_hold_resume(false);
    runtime.close_all();
}

#[test]
fn auth_start_timeout_fails_connection_as_retryable() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime =
        network_core::test_support::test_runtime_with_control_timeout(Duration::from_millis(150));
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let fixed = runtime
        .open_session(fixed_request(&gateway, 320, codec.clone()))
        .unwrap();
    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(321), codec.clone()))
        .unwrap();
    assert_eq!(gateway.open_count(), 2);
    gateway.set_hold_reads(true);
    let reader = {
        let session = fixed.clone();
        thread::spawn(move || {
            let mut buffer = [0u8; 64];
            session.read_at(0, &mut buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || {
        fixed.diagnostic_snapshot().connection.pending_request_count >= 1
    }));
    gateway.set_hold_auth_start_for_disk(gateway.disk_id(), true);
    let started = Instant::now();
    let error = runtime
        .open_session(fixed_request(&gateway, 322, codec))
        .unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Transport(_)),
        "{error:?}"
    );
    assert!(started.elapsed() < Duration::from_secs(1));
    assert!(reader.join().unwrap().is_err());
    assert!(wait_until(Duration::from_secs(2), || {
        fixed.status().lifecycle == SessionLifecycleState::Terminal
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
    assert!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::ConnectionDisconnected { .. }
        )) >= 1
    );
    gateway.set_hold_auth_start_for_disk(gateway.disk_id(), false);
    gateway.set_hold_reads(false);
    assert!(wait_until(Duration::from_secs(4), || {
        auto.status().lifecycle == SessionLifecycleState::Ready && gateway.open_count() >= 3
    }));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        1
    );
    auto.close().unwrap();
    runtime.close_all();
}

#[test]
fn auth_finish_timeout_is_connection_level_retryable() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime =
        network_core::test_support::test_runtime_with_control_timeout(Duration::from_millis(150));
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(330), codec.clone()))
        .unwrap();
    gateway.set_hold_auth_finish(true);
    let started = Instant::now();
    let error = runtime
        .open_session(fixed_request(&gateway, 331, codec))
        .unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Transport(_)),
        "{error:?}"
    );
    assert!(started.elapsed() < Duration::from_secs(1));
    assert!(wait_until(Duration::from_secs(2), || {
        auto.status().lifecycle == SessionLifecycleState::WaitingBinding
            || auto.status().lifecycle == SessionLifecycleState::Ready
    }));
    gateway.set_hold_auth_finish(false);
    assert!(wait_until(Duration::from_secs(4), || {
        auto.status().lifecycle == SessionLifecycleState::Ready
    }));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    auto.close().unwrap();
    runtime.close_all();
}

#[test]
fn session_open_timeout_is_connection_level_retryable() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime =
        network_core::test_support::test_runtime_with_control_timeout(Duration::from_millis(150));
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(340), codec.clone()))
        .unwrap();
    gateway.set_hold_open(true);
    let started = Instant::now();
    let error = runtime
        .open_session(fixed_request(&gateway, 341, codec))
        .unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Transport(_)),
        "{error:?}"
    );
    assert!(started.elapsed() < Duration::from_secs(1));
    gateway.set_hold_open(false);
    assert!(wait_until(Duration::from_secs(4), || {
        auto.status().lifecycle == SessionLifecycleState::Ready
    }));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    auto.close().unwrap();
    runtime.close_all();
}

#[test]
fn session_open_invalid_response_cleans_wire_session_and_is_fatal() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let keeper = runtime
        .open_session(fixed_request(&gateway, 640, codec.clone()))
        .unwrap();
    assert_eq!(keeper.status().lifecycle, SessionLifecycleState::Ready);
    gateway.set_open_success_body_override(Some(vec![1]));
    let error = runtime
        .open_session(fixed_request(&gateway, 641, codec.clone()))
        .unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(session, reason)| *session == 2 && *reason == 6)
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        keeper.status().lifecycle == SessionLifecycleState::Terminal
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
    gateway.set_open_success_body_override(None);
    let reopened = runtime
        .open_session(fixed_request(&gateway, 642, codec))
        .unwrap();
    assert_eq!(reopened.status().lifecycle, SessionLifecycleState::Ready);
    reopened.close().unwrap();
    runtime.close_all();
}

#[test]
fn same_batch_open_data_changed_notice_is_not_lost() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    gateway.set_data_changed_with_open(true);
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(650), codec))
        .unwrap();
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(event, NetworkRuntimeEvent::SessionDataChanged { .. })
        }) == 1
    }));
    gateway.set_data_changed_with_open(true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        session.status().lifecycle == SessionLifecycleState::Ready && gateway.open_count() >= 2
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(event, NetworkRuntimeEvent::SessionDataChanged { .. })
        }) == 2
    }));
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn route_lost_in_same_batch_as_resume_is_not_committed_ready() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        128 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(660), codec))
        .unwrap();
    let old_wire = session.diagnostic_snapshot().wire_session_id.unwrap();
    gateway.set_route_lost_with_resume(true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(4), || {
        gateway.open_count() >= 3 && session.status().lifecycle == SessionLifecycleState::Ready
    }));
    let new_wire = session.diagnostic_snapshot().wire_session_id.unwrap();
    assert!(new_wire >= 3 && new_wire != old_wire);
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    assert_eq!(runtime.connection_count(), 1);
    let payload = vec![0x4Cu8; 1024];
    session.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn opening_session_fatal_does_not_emit_terminal_event() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let (runtime, pause) = network_core::test_support::test_runtime_with_loss_callback_pause();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    gateway.set_fatal_on_renegotiate(true);
    // Force the opener to finish rollback before the dispatcher reports
    // connection loss. Releasing the last session must not lose that event.
    pause.store(true, Ordering::Release);
    let request = fixed_request(&gateway, 820, Arc::new(TestCodec::new(vec![0, 1])));
    let (tx, rx) = std::sync::mpsc::channel();
    let opener = runtime.clone();
    let worker = thread::spawn(move || {
        let _ = tx.send(opener.open_session(request));
    });
    let result = rx.recv_timeout(Duration::from_secs(2));
    let held = runtime.endpoint_count();
    pause.store(false, Ordering::Release);
    worker.join().unwrap();
    let error = result.unwrap().unwrap_err();
    assert_eq!(held, 1);
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(
                event,
                NetworkRuntimeEvent::ConnectionDisconnected { diagnostic, .. }
                    if diagnostic.reason.code() == 3
            )
        }) >= 1
    }));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    assert!(wait_until(Duration::from_secs(2), || runtime
        .endpoint_count()
        == 0));
    runtime.close_all();
}
