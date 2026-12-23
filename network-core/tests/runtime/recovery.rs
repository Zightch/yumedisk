use super::*;

#[test]
fn route_lost_recovers_on_same_connection_and_filters_old_wire_session() {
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
        .open_session(gateway.open_request(LogicalSessionId::new(10), codec))
        .unwrap();
    let old_wire = gateway.last_wire_session_id().unwrap();
    assert_eq!(old_wire, 1);
    let payload = vec![0x33u8; 4096];
    session.write_at(0, &payload).unwrap();

    gateway.send_close_notice(old_wire, SessionCloseReason::RouteLost);
    assert!(wait_until(Duration::from_secs(2), || {
        gateway.open_count() >= 2 && session.status().lifecycle == SessionLifecycleState::Ready
    }));
    let new_wire = gateway.last_wire_session_id().unwrap();
    assert_ne!(new_wire, old_wire);
    assert_eq!(runtime.connection_count(), 1);
    assert_eq!(runtime.endpoint_count(), 1);
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::RemoteSessionClosed {
                reason: SessionCloseReason::RouteLost,
                ..
            }
        )),
        1
    );
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    let mut buffer = vec![0u8; payload.len()];
    session.read_at(0, &mut buffer).unwrap();
    assert_eq!(buffer, payload);
    assert!(session.diagnostic_snapshot().reconnect_attempt_count >= 1);

    gateway.send_data_changed_notice(old_wire);
    thread::sleep(Duration::from_millis(80));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionDataChanged { .. }
        )),
        0
    );
    gateway.send_data_changed_notice(new_wire);
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(event, NetworkRuntimeEvent::SessionDataChanged { .. })
        }) == 1
    }));
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn metadata_backend_id_change_recovers_and_updates_metadata() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(13), codec))
        .unwrap();
    let old_backend = session.metadata().backend_id;
    let mut changed = session.metadata();
    changed.backend_id[0] ^= 0xFF;
    gateway.set_metadata(changed);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_count() >= 2
            && session.status().lifecycle == SessionLifecycleState::Ready
            && session.metadata().backend_id == changed.backend_id
    }));
    assert_ne!(session.metadata().backend_id, old_backend);
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    let payload = vec![0x5Au8; 2048];
    session.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn metadata_size_or_read_only_change_terminates_auto_session() {
    for change_read_only in [false, true] {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false))
                .unwrap();
        let runtime = test_runtime();
        let (events, handler) = collect_events();
        runtime.set_event_handler(handler);
        let codec = Arc::new(TestCodec::new(vec![0, 1]));
        let session = runtime
            .open_session(gateway.open_request(LogicalSessionId::new(13), codec))
            .unwrap();
        let mut changed = session.metadata();
        if change_read_only {
            changed.read_only = !changed.read_only;
        } else {
            changed.disk_size_bytes += 4096;
        }
        gateway.set_metadata(changed);
        gateway.drop_connections();
        assert!(wait_until(Duration::from_secs(3), || {
            session.status().lifecycle == SessionLifecycleState::Terminal
        }));
        assert!(wait_until(Duration::from_secs(2), || {
            event_count(&events, |event| {
                matches!(
                    event,
                    NetworkRuntimeEvent::SessionTerminal {
                        error: NetworkClientError::InvalidState("reconnect_metadata_mismatch"),
                        ..
                    }
                )
            }) == 1
        }));
        assert!(wait_until(Duration::from_secs(2), || {
            runtime.endpoint_count() == 0
        }));
        let snapshot = session.diagnostic_snapshot();
        assert!(snapshot.terminal);
        assert_eq!(snapshot.terminal_error_kind, 2);
        runtime.close_all();
    }
}

#[test]
fn open_rejected_during_recovery_retries_and_recovers() {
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
        .open_session(gateway.open_request(LogicalSessionId::new(42), codec))
        .unwrap();
    assert_eq!(session.diagnostic_snapshot().wire_session_id, Some(1));
    gateway.set_reject_next_opens(1);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_rejected_count() >= 1
            && gateway.open_count() >= 2
            && session.status().lifecycle == SessionLifecycleState::Ready
    }));
    assert_eq!(gateway.open_rejected_count(), 1);
    assert_eq!(session.diagnostic_snapshot().wire_session_id, Some(2));
    assert_eq!(runtime.endpoint_count(), 1);
    assert_eq!(runtime.connection_count(), 1);
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    let payload = vec![0x61u8; 1024];
    session.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn rejected_session_does_not_starve_healthy_session_on_same_endpoint() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        1024 * 1024,
        false,
    ))
    .unwrap();
    let disk_b = "BBBBBBBBBBBBBBBB";
    let claim_b = format!("{disk_b}{}", "b".repeat(64));
    gateway.add_valid_disk(disk_b, &claim_b);
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));

    let healthy = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(43), codec.clone()))
        .unwrap();
    let request_b = network_core::NetworkSessionRequest {
        logical_session_id: LogicalSessionId::new(44),
        server_url: gateway.server_url().clone(),
        credentials: AuthCredentials::from_claim_code(&claim_b).unwrap(),
        reconnect: ReconnectPolicy::Auto,
        codec,
    };
    let rejected = runtime.open_session(request_b).unwrap();
    assert_eq!(gateway.open_count(), 2);

    gateway.set_reject_open_for_disk(disk_b, true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        healthy.status().lifecycle == SessionLifecycleState::Ready
            && gateway.open_count() >= 3
            && rejected.status().lifecycle != SessionLifecycleState::Ready
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        gateway.open_rejected_count() >= 2
    }));
    assert_eq!(healthy.status().lifecycle, SessionLifecycleState::Ready);
    assert_ne!(rejected.status().lifecycle, SessionLifecycleState::Ready);

    gateway.set_reject_open_for_disk(disk_b, false);
    assert!(wait_until(Duration::from_secs(3), || {
        rejected.status().lifecycle == SessionLifecycleState::Ready
            && gateway.open_count() >= 4
            && healthy.status().lifecycle == SessionLifecycleState::Ready
    }));
    let payload = vec![0x37u8; 2048];
    healthy.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    rejected.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    healthy.close().unwrap();
    rejected.close().unwrap();
    runtime.close_all();
}

#[derive(Clone, Copy)]
enum DescribeFault {
    Timeout,
    Status,
    Body,
}

#[test]
fn describe_faults_during_restore_are_session_level_and_auto_recovers() {
    for fault in [
        DescribeFault::Timeout,
        DescribeFault::Status,
        DescribeFault::Body,
    ] {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false))
                .unwrap();
        let runtime = network_core::test_support::test_runtime_with_control_timeout(
            Duration::from_millis(150),
        );
        let (events, handler) = collect_events();
        runtime.set_event_handler(handler);
        let codec = Arc::new(TestCodec::new(vec![0, 1]));
        let session = runtime
            .open_session(gateway.open_request(LogicalSessionId::new(400), codec.clone()))
            .unwrap();
        let old_wire = session.diagnostic_snapshot().wire_session_id.unwrap();
        match fault {
            DescribeFault::Timeout => gateway.set_hold_describe(true),
            DescribeFault::Status => gateway.set_describe_status(Some(0x1003)),
            DescribeFault::Body => gateway.set_describe_body_override(Some(vec![0; 6])),
        }
        gateway.drop_connections();
        assert!(wait_until(Duration::from_secs(3), || {
            gateway
                .close_notice_reasons()
                .iter()
                .any(|(session, reason)| *session != old_wire && *reason == 6)
        }));
        match fault {
            DescribeFault::Timeout => gateway.set_hold_describe(false),
            DescribeFault::Status => gateway.set_describe_status(None),
            DescribeFault::Body => gateway.set_describe_body_override(None),
        }
        assert!(wait_until(Duration::from_secs(4), || {
            session.status().lifecycle == SessionLifecycleState::Ready && gateway.open_count() >= 3
        }));
        assert_eq!(
            event_count(&events, |event| matches!(
                event,
                NetworkRuntimeEvent::SessionTerminal { .. }
            )),
            0
        );
        assert_eq!(runtime.connection_count(), 1);
        let payload = vec![0x51u8; 2048];
        session.write_at(0, &payload).unwrap();
        let mut out = vec![0u8; payload.len()];
        session.read_at(0, &mut out).unwrap();
        assert_eq!(out, payload);
        session.close().unwrap();
        runtime.close_all();
    }
}

#[test]
fn close_during_auth_handshake_does_not_block_other_recovery_sessions() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        128 * 1024,
        false,
    ))
    .unwrap();
    let disk_b = "BBBBBBBBBBBBBBBB";
    let claim_b = format!("{disk_b}{}", "b".repeat(64));
    gateway.add_valid_disk(disk_b, &claim_b);
    let runtime =
        network_core::test_support::test_runtime_with_control_timeout(Duration::from_secs(5));
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session_a = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(600), codec.clone()))
        .unwrap();
    let request_b = network_core::NetworkSessionRequest {
        logical_session_id: LogicalSessionId::new(601),
        server_url: gateway.server_url().clone(),
        credentials: AuthCredentials::from_claim_code(&claim_b).unwrap(),
        reconnect: ReconnectPolicy::Auto,
        codec,
    };
    let session_b = runtime.open_session(request_b).unwrap();
    assert_eq!(gateway.open_count(), 2);

    gateway.set_hold_auth_start_for_disk(gateway.disk_id(), true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.auth_held_count() >= 1
    }));
    let started = Instant::now();
    let closer = {
        let session = session_a.clone();
        thread::spawn(move || session.close())
    };
    assert!(wait_until(Duration::from_secs(2), || {
        session_a.status().lifecycle == SessionLifecycleState::Closed
    }));
    closer.join().unwrap().unwrap();
    assert!(wait_until(Duration::from_secs(2), || {
        session_b.status().lifecycle == SessionLifecycleState::Ready && gateway.open_count() >= 3
    }));
    assert!(started.elapsed() < Duration::from_secs(2));
    assert!(gateway.auth_held_count() >= 1);
    gateway.set_hold_auth_start_for_disk(gateway.disk_id(), false);

    let payload = vec![0x39u8; 1024];
    session_b.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session_b.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    session_b.close().unwrap();
    runtime.close_all();
}

#[test]
fn route_loss_can_retry_recovery_spawn_without_blocking_the_dispatcher() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = network_core::test_support::test_runtime_with_recovery_spawn_failures(1);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(681), codec))
        .unwrap();
    gateway.send_close_notice(
        gateway.last_wire_session_id().unwrap(),
        SessionCloseReason::RouteLost,
    );
    assert!(wait_until(Duration::from_secs(4), || {
        gateway.open_count() >= 2 && session.status().lifecycle == SessionLifecycleState::Ready
    }));
    session.read_at(0, &mut [0; 512]).unwrap();
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn recovery_spawn_failure_falls_back_without_stopping_progress() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = network_core::test_support::test_runtime_with_recovery_spawn_failures(1);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(680), codec))
        .unwrap();
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(4), || {
        session.status().lifecycle == SessionLifecycleState::Ready
            && gateway.open_count() >= 2
            && runtime.endpoint_count() == 1
            && runtime.connection_count() == 1
    }));
    let payload = vec![0x2Du8; 1024];
    session.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn failed_recovery_worker_start_does_not_leave_waiters_stranded() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 65536, false)).unwrap();
    let runtime = network_core::test_support::test_runtime_with_recovery_spawn_failures(2);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(682), codec.clone()))
        .unwrap();
    let first_wire = gateway.last_wire_session_id().unwrap();
    let other = runtime
        .open_session(fixed_request(&gateway, 683, codec))
        .unwrap();
    gateway.send_close_notice(first_wire, SessionCloseReason::RouteLost);
    assert!(wait_until(Duration::from_secs(2), || session
        .status()
        .lifecycle
        == SessionLifecycleState::Terminal));
    assert!(matches!(
        session.read_at(0, &mut [0; 512]),
        Err(NetworkClientError::Transport(_))
    ));
    other.read_at(0, &mut [0; 512]).unwrap();
    other.close().unwrap();
    runtime.close_all();
}
