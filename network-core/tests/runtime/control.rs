use super::*;

#[test]
fn refresh_compact_changes_version_and_data_still_works() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        256 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1, 2, 3]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(5), codec.clone()))
        .unwrap();
    assert_eq!(session.compact_version(), Some(3));

    codec.set_versions(vec![0, 1]);
    session.refresh_compact().unwrap();
    assert_eq!(session.compact_version(), Some(1));

    let payload = vec![0x5Au8; 80_000];
    session.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);

    codec.set_versions(vec![0]);
    session.refresh_compact().unwrap();
    assert_eq!(session.compact_version(), Some(0));
    let mixed: Vec<u8> = (0..70_000).map(|index| (index % 253) as u8).collect();
    session.write_at(1000, &mixed).unwrap();
    let mut out2 = vec![0u8; mixed.len()];
    session.read_at(1000, &mut out2).unwrap();
    assert_eq!(out2, mixed);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn early_pause_ack_closes_only_target_session() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let keeper = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(101), codec.clone()))
        .unwrap();
    let session = runtime
        .open_session(fixed_request(&gateway, 1, codec))
        .unwrap();
    let fixed_wire = gateway.last_wire_session_id().unwrap();
    gateway.set_hold_reads(true);
    gateway.set_pause_ack_early(true);
    let reader = {
        let session = session.clone();
        thread::spawn(move || {
            let mut buffer = vec![0u8; 256];
            let result = session.read_at(0, &mut buffer);
            (result, buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || {
        let snapshot = session.diagnostic_snapshot();
        snapshot.connection.pending_request_count >= 1
            && snapshot.connection.oldest_request_operation == 0x10
    }));
    let error = session.refresh_compact().unwrap_err();
    assert!(matches!(error, NetworkClientError::Protocol(_)));
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Terminal);
    let (read_result, _) = reader.join().unwrap();
    assert!(read_result.is_err());
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(session_id, reason)| *session_id == fixed_wire && *reason == 6)
    }));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        1
    );
    gateway.set_hold_reads(false);
    assert_eq!(keeper.status().lifecycle, SessionLifecycleState::Ready);
    let payload = vec![0x42u8; 1024];
    keeper.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    keeper.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    keeper.close().unwrap();
    runtime.close_all();
}

#[test]
fn pause_drains_outstanding_read_before_ack() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        256 * 1024,
        false,
    ))
    .unwrap();
    let mut initial = vec![0u8; 256 * 1024];
    for (index, byte) in initial.iter_mut().enumerate() {
        *byte = (index % 239) as u8;
    }
    gateway.set_data(initial.clone());
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(fixed_request(&gateway, 2, codec.clone()))
        .unwrap();
    gateway.set_hold_reads(true);
    let reader = {
        let session = session.clone();
        thread::spawn(move || {
            let mut buffer = vec![0u8; 192 * 1024];
            let result = session.read_at(128, &mut buffer);
            (result, buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || {
        let snapshot = session.diagnostic_snapshot();
        snapshot.connection.pending_request_count >= 3
            && snapshot.connection.oldest_request_operation == 0x10
    }));
    codec.set_versions(vec![0, 1]);
    session.refresh_compact().unwrap();
    assert_eq!(session.compact_version(), Some(1));
    let (read_result, buffer) = reader.join().unwrap();
    read_result.unwrap();
    assert_eq!(&buffer[..], &initial[128..128 + 192 * 1024]);
    gateway.set_hold_reads(false);
    session.close().unwrap();
    runtime.close_all();
}

#[derive(Clone, Copy)]
enum RefreshFault {
    RenegotiateStatus,
    RenegotiateBody,
    PauseBody,
    ResumeStatus,
    ResumeBody,
    SelectedMismatch,
}

#[test]
fn refresh_compact_faults_are_session_level_for_fixed_sessions() {
    for fault in [
        RefreshFault::RenegotiateStatus,
        RefreshFault::RenegotiateBody,
        RefreshFault::PauseBody,
        RefreshFault::ResumeStatus,
        RefreshFault::ResumeBody,
        RefreshFault::SelectedMismatch,
    ] {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false))
                .unwrap();
        let runtime = test_runtime();
        let codec = Arc::new(TestCodec::new(vec![0, 1]));
        let keeper = runtime
            .open_session(gateway.open_request(LogicalSessionId::new(500), codec.clone()))
            .unwrap();
        let fixed = runtime
            .open_session(fixed_request(&gateway, 501, codec))
            .unwrap();
        let fixed_wire = fixed.diagnostic_snapshot().wire_session_id.unwrap();
        match fault {
            RefreshFault::RenegotiateStatus => gateway.set_renegotiate_status(Some(0x1201)),
            RefreshFault::RenegotiateBody => gateway.set_renegotiate_body_override(Some(vec![0])),
            RefreshFault::PauseBody => gateway.set_pause_body_override(Some(vec![1])),
            RefreshFault::ResumeStatus => gateway.set_resume_status(Some(0x1201)),
            RefreshFault::ResumeBody => gateway.set_resume_body_override(Some(vec![1])),
            RefreshFault::SelectedMismatch => {
                gateway.set_server_versions(vec![0, 2]);
                gateway.set_selected_version_override(Some(2));
            }
        }
        assert!(fixed.refresh_compact().is_err());
        assert_eq!(fixed.status().lifecycle, SessionLifecycleState::Terminal);
        assert!(wait_until(Duration::from_secs(2), || {
            gateway
                .close_notice_reasons()
                .iter()
                .any(|(session, reason)| *session == fixed_wire && *reason == 6)
        }));
        assert_eq!(keeper.status().lifecycle, SessionLifecycleState::Ready);
        assert_eq!(runtime.connection_count(), 1);
        gateway.set_renegotiate_status(None);
        gateway.set_renegotiate_body_override(None);
        gateway.set_pause_body_override(None);
        gateway.set_resume_status(None);
        gateway.set_resume_body_override(None);
        gateway.set_server_versions(vec![0, 1, 2, 3]);
        gateway.set_selected_version_override(None);
        let payload = vec![0x21u8; 1024];
        keeper.write_at(0, &payload).unwrap();
        let mut out = vec![0u8; payload.len()];
        keeper.read_at(0, &mut out).unwrap();
        assert_eq!(out, payload);
        keeper.close().unwrap();
        runtime.close_all();
    }
}

#[test]
fn refresh_compact_control_timeouts_recover_auto_sessions() {
    for hold_resume in [false, true] {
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
            .open_session(gateway.open_request(LogicalSessionId::new(510), codec))
            .unwrap();
        let old_wire = session.diagnostic_snapshot().wire_session_id.unwrap();
        if hold_resume {
            gateway.set_hold_resume(true);
        } else {
            gateway.set_hold_renegotiate(true);
        }
        let started = Instant::now();
        let error = session.refresh_compact().unwrap_err();
        assert!(
            matches!(error, NetworkClientError::Protocol(_)),
            "{error:?}"
        );
        assert!(started.elapsed() >= Duration::from_millis(100));
        assert!(started.elapsed() < Duration::from_secs(1));
        assert_ne!(session.status().lifecycle, SessionLifecycleState::Terminal);
        assert!(wait_until(Duration::from_secs(2), || {
            gateway
                .close_notice_reasons()
                .iter()
                .any(|(wire, reason)| *wire == old_wire && *reason == 6)
        }));
        gateway.set_hold_resume(false);
        gateway.set_hold_renegotiate(false);
        assert!(wait_until(Duration::from_secs(4), || {
            session.status().lifecycle == SessionLifecycleState::Ready && gateway.open_count() >= 2
        }));
        assert_eq!(
            event_count(&events, |event| matches!(
                event,
                NetworkRuntimeEvent::SessionTerminal { .. }
            )),
            0
        );
        assert_eq!(runtime.connection_count(), 1);
        let payload = vec![0x66u8; 512];
        session.write_at(0, &payload).unwrap();
        let mut out = vec![0u8; payload.len()];
        session.read_at(0, &mut out).unwrap();
        assert_eq!(out, payload);
        session.close().unwrap();
        runtime.close_all();
    }
}

#[test]
fn refresh_during_restore_waits_for_commit_and_uses_new_versions() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        128 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(610), codec.clone()))
        .unwrap();
    assert_eq!(session.compact_version(), Some(1));
    gateway.set_pause_describe_response(true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.describe_count() >= 2
    }));
    codec.set_versions(vec![0, 1, 2]);
    let refresher = {
        let session = session.clone();
        thread::spawn(move || session.refresh_compact())
    };
    thread::sleep(Duration::from_millis(120));
    assert!(!refresher.is_finished());
    assert_ne!(session.status().lifecycle, SessionLifecycleState::Ready);
    gateway.set_pause_describe_response(false);
    refresher.join().unwrap().unwrap();
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);
    assert_eq!(session.compact_version(), Some(2));
    assert_eq!(gateway.open_count(), 2);
    let payload = vec![0x77u8; 1024];
    session.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn old_generation_data_counts_do_not_block_new_binding_refresh() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        128 * 1024,
        false,
    ))
    .unwrap();
    let mut initial = vec![0u8; 128 * 1024];
    for (index, byte) in initial.iter_mut().enumerate() {
        *byte = ((index * 11 + 5) % 251) as u8;
    }
    gateway.set_data(initial.clone());
    let runtime = test_runtime();
    let codec = Arc::new(BlockingDecodeCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(620), codec.clone()))
        .unwrap();
    codec.block();
    let reader = {
        let session = session.clone();
        thread::spawn(move || {
            let mut buffer = vec![0u8; 1024];
            let result = session.read_at(0, &mut buffer);
            (result, buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || codec.entered()));
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        session.status().lifecycle == SessionLifecycleState::Ready
            && gateway.open_count() >= 2
            && session.diagnostic_snapshot().wire_session_id == Some(2)
    }));
    let started = Instant::now();
    session.refresh_compact().unwrap();
    assert!(started.elapsed() < Duration::from_secs(1));
    codec.release();
    let _ = reader.join().unwrap();
    let payload = vec![0xA5u8; 2048];
    session.write_at(1024, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    session.read_at(1024, &mut out).unwrap();
    assert_eq!(out, payload);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn refresh_compact_while_waiting_binding_does_not_report_success() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(670), codec))
        .unwrap();
    gateway.set_reject_open_for_disk(gateway.disk_id(), true);
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        session.status().lifecycle == SessionLifecycleState::WaitingBinding
            && gateway.open_rejected_count() >= 1
    }));
    let result = session.refresh_compact();
    assert!(
        result.is_err(),
        "refresh must not report success while waiting"
    );
    assert_ne!(session.status().lifecycle, SessionLifecycleState::Ready);
    gateway.set_reject_open_for_disk(gateway.disk_id(), false);
    assert!(wait_until(Duration::from_secs(4), || {
        session.status().lifecycle == SessionLifecycleState::Ready
    }));
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn pause_wait_has_no_control_timeout_while_renegotiate_and_resume_do() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime =
        network_core::test_support::test_runtime_with_control_timeout(Duration::from_millis(150));
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(810), codec))
        .unwrap();
    gateway.set_hold_pause_response(true);
    let refresher = {
        let session = session.clone();
        thread::spawn(move || session.refresh_compact())
    };
    assert!(wait_until(Duration::from_secs(2), || {
        gateway.pause_request_count() >= 1
    }));
    thread::sleep(Duration::from_millis(350));
    assert!(!refresher.is_finished(), "pause wait must not time out");
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);
    gateway.set_hold_pause_response(false);
    refresher.join().unwrap().unwrap();
    assert_eq!(session.compact_version(), Some(1));
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);

    gateway.set_hold_renegotiate(true);
    let started = Instant::now();
    let error = session.refresh_compact().unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert!(started.elapsed() >= Duration::from_millis(100));
    assert!(started.elapsed() < Duration::from_secs(1));
    gateway.set_hold_renegotiate(false);
    assert!(wait_until(Duration::from_secs(4), || {
        session.status().lifecycle == SessionLifecycleState::Ready && gateway.open_count() >= 2
    }));
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn pause_wait_is_interrupted_by_close() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime =
        network_core::test_support::test_runtime_with_control_timeout(Duration::from_secs(5));
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(fixed_request(&gateway, 815, codec))
        .unwrap();
    gateway.set_hold_pause_response(true);
    let refresher = {
        let session = session.clone();
        thread::spawn(move || session.refresh_compact())
    };
    assert!(wait_until(Duration::from_secs(2), || {
        gateway.pause_request_count() >= 1
    }));
    let started = Instant::now();
    session.close().unwrap();
    assert!(started.elapsed() < Duration::from_secs(1));
    assert!(refresher.join().unwrap().is_err());
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Closed);
    gateway.set_hold_pause_response(false);
    runtime.close_all();
}

#[test]
fn pause_and_close_leave_other_sessions_pending_reads_alone() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 65536, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let first = runtime
        .open_session(fixed_request(&gateway, 1, codec.clone()))
        .unwrap();
    let second = runtime
        .open_session(fixed_request(&gateway, 2, codec))
        .unwrap();
    gateway.set_hold_reads(true);
    let (tx, rx) = std::sync::mpsc::channel();
    let reader = second.clone();
    let handle = thread::spawn(move || tx.send(reader.read_at(0, &mut [0; 512])).unwrap());
    assert!(wait_until(Duration::from_secs(2), || gateway
        .read_request_count()
        == 1));
    first.refresh_compact().unwrap();
    first.close().unwrap();
    assert!(wait_until(Duration::from_secs(2), || !gateway
        .close_notice_reasons()
        .is_empty()));
    assert_eq!(
        second
            .diagnostic_snapshot()
            .connection
            .oldest_request_operation,
        0x10
    );
    second.refresh_compact().unwrap();
    rx.recv_timeout(Duration::from_secs(2)).unwrap().unwrap();
    handle.join().unwrap();
    second.close().unwrap();
    runtime.close_all();
}
