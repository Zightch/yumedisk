use super::*;

#[test]
fn diagnostic_snapshot_contains_session_connection_and_transport_fields() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        128 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1, 2]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(19), codec))
        .unwrap();
    let snapshot = session.diagnostic_snapshot();
    assert_eq!(snapshot.session_id, 19);
    assert_eq!(snapshot.logical_session_id, LogicalSessionId::new(19));
    assert_eq!(snapshot.wire_session_id, Some(1));
    assert_eq!(snapshot.lifecycle_state, SessionLifecycleState::Ready);
    assert!(snapshot.terminal_available);
    assert!(!snapshot.terminal);
    assert_eq!(snapshot.terminal_error_kind, 0);
    assert!(snapshot.connection_alive);
    assert!(snapshot.session_active_available);
    assert!(snapshot.session_active);
    assert!(snapshot.reconnect_enabled);
    assert_eq!(snapshot.reconnect_state, 0);
    assert_eq!(snapshot.reconnect_generation, 1);
    assert_eq!(snapshot.reconnect_attempt_count, 0);
    assert_eq!(snapshot.reconnect_blocked_io, 0);
    let connection = &snapshot.connection;
    assert!(connection.pending_available);
    assert_eq!(connection.active_session_count, 1);
    assert_eq!(connection.auth_grant_count, 0);
    assert!(connection.connected);
    assert!(connection.lifecycle_available);
    assert!(!connection.lifecycle_closed);
    assert!(!connection.auth_in_flight);
    assert!(!connection.open_in_flight);
    assert!(!connection.notice_handler_in_flight);
    assert!(!connection.response_handler_in_flight);
    let transport = connection.transport.as_ref().expect("transport snapshot");
    assert!(transport.connected);
    assert!(transport.queue_available);
    assert!(!transport.queue_closed);
    assert_eq!(transport.driver_state, 0);
    let _ = (
        connection.captured_micros,
        connection.pending_request_count,
        connection.notice_queue_depth,
        connection.heartbeat_request_id,
        connection.heartbeat_sent_age_micros,
        connection.heartbeat_deadline_remaining_micros,
        connection.last_heartbeat_response_age_micros,
        transport.captured_micros,
        transport.read_bytes,
        transport.write_bytes,
        transport.estimated_bandwidth_bytes_per_second,
        transport.last_read_progress_age_micros,
        transport.last_write_progress_age_micros,
    );

    gateway.send_data_changed_notice(1);
    assert!(wait_until(Duration::from_secs(2), || {
        event_count(&events, |event| {
            matches!(
                event,
                NetworkRuntimeEvent::SessionDataChanged { logical_session_id }
                    if *logical_session_id == LogicalSessionId::new(19)
            )
        }) == 1
    }));

    gateway.set_hold_reads(true);
    let reader = {
        let session = session.clone();
        thread::spawn(move || {
            let mut buffer = vec![0u8; 1024];
            session.read_at(77, &mut buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || {
        let snapshot = session.diagnostic_snapshot();
        snapshot.connection.pending_request_count >= 1
            && snapshot.connection.oldest_request_operation == 0x10
            && snapshot.connection.oldest_request_offset == 77
            && snapshot.connection.oldest_request_length == 1024
            && snapshot.connection.oldest_request_id != 0
            && snapshot.connection.oldest_request_session_id == 1
    }));
    let pending = session.diagnostic_snapshot();
    assert!(pending.connection.oldest_request_age_micros < 10_000_000);
    session.close().unwrap();
    assert!(reader.join().unwrap().is_err());
    let closed = session.diagnostic_snapshot();
    assert!(closed.terminal_available);
    assert!(!closed.terminal);
    assert!(!closed.connection_alive);
    assert!(!closed.session_active);
    assert_eq!(closed.lifecycle_state, SessionLifecycleState::Closed);
    assert!(closed.connection.transport.is_some());
    runtime.close_all();
}

#[test]
fn status_snapshot_and_close_all_event_filtering() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(20), codec))
        .unwrap();
    let status = session.status();
    assert_eq!(status.lifecycle, SessionLifecycleState::Ready);
    assert!(status.connection_available);
    assert!(!status.reconnecting);
    assert!(status.auto_reconnect);
    session.ensure_usable().unwrap();
    session.wait_until_available().unwrap();

    runtime.close_all();
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Closed);
    assert!(!session.status().connection_available);
    assert!(!session.status().reconnecting);
    assert!(session.ensure_usable().is_err());
    assert!(session.wait_until_available().is_err());
    assert!(gateway.close_notice_reasons().is_empty());
    assert!(events.lock().unwrap_or_else(|e| e.into_inner()).is_empty());
    assert_eq!(runtime.endpoint_count(), 0);
    assert_eq!(runtime.connection_count(), 0);
}
