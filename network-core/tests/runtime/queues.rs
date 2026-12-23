use super::*;

fn queue_full_sessions(
    gateway: &MockGateway,
    runtime: &network_core::NetworkRuntime,
) -> Vec<network_core::DiskSession> {
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    (0..8)
        .map(|index| {
            runtime
                .open_session(
                    gateway.open_request(LogicalSessionId::new(60 + index), codec.clone()),
                )
                .unwrap()
        })
        .collect()
}

fn wait_for_normal_queue_full(sessions: &[network_core::DiskSession]) -> bool {
    wait_until(Duration::from_secs(4), || {
        sessions.iter().any(|session| {
            let snapshot = session.diagnostic_snapshot();
            snapshot
                .connection
                .transport
                .as_ref()
                .is_some_and(|transport| {
                    transport.normal_queue_depth >= 1
                        && snapshot.connection.pending_request_count >= 2
                })
        })
    })
}

#[test]
fn full_normal_queue_waits_without_recovery_and_session_close_wakes() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        16 * 1024 * 1024,
        false,
    ))
    .unwrap();
    let (runtime, write_pause) =
        network_core::test_support::test_runtime_with_small_queues_and_pause(4, 2, 1);
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let sessions = queue_full_sessions(&gateway, &runtime);
    assert_eq!(gateway.open_count(), 8);
    write_pause.store(true, std::sync::atomic::Ordering::Release);
    let chunk_size = 1024 * 1024;
    let mut writers: Vec<_> = sessions
        .iter()
        .enumerate()
        .map(|(index, session)| {
            let session = session.clone();
            let data = vec![(index as u8).wrapping_add(1); chunk_size];
            thread::spawn(move || session.write_at((index * chunk_size) as u64, &data))
        })
        .collect();
    assert!(wait_for_normal_queue_full(&sessions));
    thread::sleep(Duration::from_millis(150));
    assert!(writers.iter().all(|writer| !writer.is_finished()));
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::ConnectionDisconnected { .. }
        )),
        0
    );
    assert_eq!(gateway.open_count(), 8);
    assert_eq!(runtime.connection_count(), 1);
    let snapshot = sessions[0].diagnostic_snapshot();
    assert_eq!(snapshot.wire_session_id, Some(1));
    assert!(snapshot.connection_alive);
    assert!(snapshot.connection.pending_request_count >= 1);
    assert_eq!(sessions[0].status().lifecycle, SessionLifecycleState::Ready);

    let close_session = sessions[0].clone();
    let closer = thread::spawn(move || close_session.close());
    assert!(wait_until(Duration::from_secs(2), || writers[0].is_finished()));
    let first_writer = writers.remove(0);
    assert!(first_writer.join().unwrap().is_err());
    write_pause.store(false, std::sync::atomic::Ordering::Release);
    assert!(closer.join().unwrap().is_ok());
    for session in &sessions[1..] {
        let _ = session.close();
    }
    for writer in writers {
        let _ = writer.join();
    }
    runtime.close_all();
}

#[test]
fn full_normal_queue_is_woken_by_connection_close() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        16 * 1024 * 1024,
        false,
    ))
    .unwrap();
    let (runtime, write_pause) =
        network_core::test_support::test_runtime_with_small_queues_and_pause(4, 2, 1);
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let sessions: Vec<_> = (0..8)
        .map(|index| {
            runtime
                .open_session(fixed_request(&gateway, 70 + index, codec.clone()))
                .unwrap()
        })
        .collect();
    write_pause.store(true, std::sync::atomic::Ordering::Release);
    let chunk_size = 1024 * 1024;
    let writers: Vec<_> = sessions
        .iter()
        .enumerate()
        .map(|(index, session)| {
            let session = session.clone();
            let data = vec![0x5Au8; chunk_size];
            thread::spawn(move || session.write_at((index * chunk_size) as u64, &data))
        })
        .collect();
    assert!(wait_until(Duration::from_secs(4), || {
        sessions.iter().any(|session| {
            let snapshot = session.diagnostic_snapshot();
            snapshot
                .connection
                .transport
                .as_ref()
                .is_some_and(|transport| {
                    transport.normal_queue_depth >= 1
                        && snapshot.connection.pending_request_count >= 2
                })
        })
    }));
    gateway.drop_connections();
    assert!(wait_until(Duration::from_secs(3), || {
        writers.iter().all(|writer| writer.is_finished())
    }));
    for writer in writers {
        assert!(writer.join().unwrap().is_err());
    }
    assert!(wait_until(Duration::from_secs(3), || {
        event_count(&events, |event| {
            matches!(event, NetworkRuntimeEvent::ConnectionDisconnected { .. })
        }) >= 1
    }));
    assert!(wait_until(Duration::from_secs(3), || {
        sessions
            .iter()
            .all(|session| session.status().lifecycle == SessionLifecycleState::Terminal)
            && runtime.endpoint_count() == 0
    }));
    write_pause.store(false, std::sync::atomic::Ordering::Release);
    runtime.close_all();
}

#[test]
fn full_urgent_queue_close_notices_wait_within_deadline() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let (runtime, write_pause) =
        network_core::test_support::test_runtime_with_small_queues_and_pause(4, 1, 4);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let first = runtime
        .open_session(fixed_request(&gateway, 80, codec.clone()))
        .unwrap();
    let second = runtime
        .open_session(fixed_request(&gateway, 81, codec))
        .unwrap();
    let first_wire = first
        .diagnostic_snapshot()
        .wire_session_id
        .expect("first wire session");
    let second_wire = second
        .diagnostic_snapshot()
        .wire_session_id
        .expect("second wire session");
    write_pause.store(true, std::sync::atomic::Ordering::Release);
    let first_closer = {
        let session = first.clone();
        thread::spawn(move || session.close())
    };
    let second_closer = {
        let session = second.clone();
        thread::spawn(move || session.close())
    };
    thread::sleep(Duration::from_millis(100));
    assert!(!first_closer.is_finished());
    assert!(!second_closer.is_finished());
    write_pause.store(false, std::sync::atomic::Ordering::Release);
    assert!(wait_until(Duration::from_secs(2), || {
        first_closer.is_finished() && second_closer.is_finished()
    }));
    assert!(first_closer.join().unwrap().is_ok());
    assert!(second_closer.join().unwrap().is_ok());
    assert!(wait_until(Duration::from_secs(2), || {
        let notices = gateway.close_notice_reasons();
        notices
            .iter()
            .any(|(id, reason)| *id == first_wire && *reason == 5)
            && notices
                .iter()
                .any(|(id, reason)| *id == second_wire && *reason == 5)
    }));
    assert_eq!(runtime.connection_count(), 0);
    runtime.close_all();
}
