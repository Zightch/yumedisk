use super::*;

struct FailingEncodeCodec;

impl PayloadCodec for FailingEncodeCodec {
    fn advertised_versions(&self) -> Vec<u16> {
        vec![0, 1]
    }

    fn encode(
        &self,
        _version: u16,
        _input: &[u8],
        _bandwidth_gbps: Option<f64>,
    ) -> Result<EncodedPayload, CodecError> {
        Err(CodecError::EncodeFailed("boom".to_owned()))
    }

    fn decode(
        &self,
        _version: u16,
        encoded: &EncodedPayload,
        expected_len: usize,
    ) -> Result<Vec<u8>, CodecError> {
        match encoded.compress {
            0 if encoded.payload.len() == expected_len => Ok(encoded.payload.clone()),
            255 if encoded.payload.len() == 1 => Ok(vec![encoded.payload[0]; expected_len]),
            other => Err(CodecError::UnsupportedCompress {
                version: 0,
                compress: other,
            }),
        }
    }
}

#[test]
fn large_io_splits_and_empty_and_overflow_validation() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        4 * 1024 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(7), codec))
        .unwrap();

    let mut empty = [];
    session.read_at(10, &mut empty).unwrap();
    session.write_at(10, &[]).unwrap();

    assert!(matches!(
        session.read_at(u64::MAX, &mut [0u8; 8]),
        Err(NetworkClientError::InvalidArgument("offset"))
    ));
    assert!(matches!(
        session.write_at(u64::MAX, &[1u8; 8]),
        Err(NetworkClientError::InvalidArgument("offset"))
    ));

    let size = 2 * 65 * 1024 + 321;
    let data: Vec<u8> = (0..size)
        .map(|index| ((index * 17 + 3) % 251) as u8)
        .collect();
    session.write_at(4097, &data).unwrap();
    assert_eq!(&gateway.data()[4097..4097 + size], data.as_slice());
    let mut buffer = vec![0u8; size];
    session.read_at(4097, &mut buffer).unwrap();
    assert_eq!(buffer, data);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn stalled_multiframe_read_allows_shared_read_and_adjacent_write() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        4 * 1024 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(BlockingDecodeCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(8), codec.clone()))
        .unwrap();
    let len = 128 * 1024;
    codec.block();
    let reader = session.clone();
    let first = thread::spawn(move || reader.read_at(0, &mut vec![0; len]));
    let split = wait_until(Duration::from_secs(2), || {
        codec.entered() && gateway.read_request_count() == 2
    });
    let reader = session.clone();
    let shared = thread::spawn(move || reader.read_at(0, &mut [0; 1]));
    let writer = session.clone();
    let adjacent = thread::spawn(move || writer.write_at(len as u64, &vec![7; len]));
    let parallel = wait_until(Duration::from_secs(2), || {
        gateway.read_request_count() == 3 && adjacent.is_finished()
    });
    codec.release();
    first.join().unwrap().unwrap();
    shared.join().unwrap().unwrap();
    adjacent.join().unwrap().unwrap();
    assert!(split && parallel);
    assert_eq!(&gateway.data()[len..2 * len], vec![7; len]);
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn blocked_read_waits_for_new_binding_and_retries() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let mut initial = vec![0u8; 64 * 1024];
    for (index, byte) in initial.iter_mut().enumerate() {
        *byte = ((index * 7 + 1) % 251) as u8;
    }
    gateway.set_data(initial.clone());
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(18), codec))
        .unwrap();
    gateway.set_hold_reads(true);
    let reader = {
        let session = session.clone();
        thread::spawn(move || {
            let mut buffer = vec![0u8; 2048];
            let result = session.read_at(300, &mut buffer);
            (result, buffer)
        })
    };
    assert!(wait_until(Duration::from_secs(2), || {
        let snapshot = session.diagnostic_snapshot();
        snapshot.connection.pending_request_count >= 1
            && snapshot.connection.oldest_request_operation == 0x10
    }));
    gateway.drop_connections();
    gateway.set_hold_reads(false);
    let (result, buffer) = reader.join().unwrap();
    result.unwrap();
    assert_eq!(&buffer[..], &initial[300..300 + 2048]);
    assert!(wait_until(Duration::from_secs(2), || {
        gateway.open_count() >= 2 && session.status().lifecycle == SessionLifecycleState::Ready
    }));
    assert!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::ConnectionDisconnected { .. }
        )) >= 1
    );
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn unconfirmed_write_is_not_retried_automatically() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(21), codec))
        .unwrap();
    gateway.set_drop_after_write(true);
    let payload: Vec<u8> = (0..2000).map(|index| (index % 251) as u8).collect();
    let error = session.write_at(10, &payload).unwrap_err();
    assert!(matches!(
        error,
        NetworkClientError::Transport(_) | NetworkClientError::SessionUnavailable
    ));
    assert_eq!(gateway.write_count(), 1);
    assert!(wait_until(Duration::from_secs(3), || {
        gateway.open_count() >= 2 && session.status().lifecycle == SessionLifecycleState::Ready
    }));
    assert_eq!(gateway.write_count(), 1);
    assert_eq!(&gateway.data()[10..10 + payload.len()], payload.as_slice());
    session.write_at(0, &[9u8; 16]).unwrap();
    assert_eq!(gateway.write_count(), 2);
    session.close().unwrap();
    runtime.close_all();
}

struct RecordingCodec {
    versions: Vec<u16>,
    seen: Arc<Mutex<Vec<Option<f64>>>>,
}

impl PayloadCodec for RecordingCodec {
    fn advertised_versions(&self) -> Vec<u16> {
        self.versions.clone()
    }

    fn encode(
        &self,
        _version: u16,
        input: &[u8],
        bandwidth_gbps: Option<f64>,
    ) -> Result<EncodedPayload, CodecError> {
        self.seen
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .push(bandwidth_gbps);
        let first = input[0];
        if input.iter().all(|byte| *byte == first) {
            Ok(EncodedPayload {
                compress: 255,
                payload: vec![first],
            })
        } else {
            Ok(EncodedPayload {
                compress: 0,
                payload: input.to_vec(),
            })
        }
    }

    fn decode(
        &self,
        _version: u16,
        encoded: &EncodedPayload,
        expected_len: usize,
    ) -> Result<Vec<u8>, CodecError> {
        match encoded.compress {
            0 if encoded.payload.len() == expected_len => Ok(encoded.payload.clone()),
            255 if encoded.payload.len() == 1 => Ok(vec![encoded.payload[0]; expected_len]),
            other => Err(CodecError::UnsupportedCompress {
                version: 0,
                compress: other,
            }),
        }
    }
}

#[test]
fn write_passes_live_bandwidth_estimate_to_codec() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let seen = Arc::new(Mutex::new(Vec::new()));
    let codec = Arc::new(RecordingCodec {
        versions: vec![0, 1],
        seen: Arc::clone(&seen),
    });
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(41), codec))
        .unwrap();
    let data: Vec<u8> = (0..4096).map(|index| (index % 251) as u8).collect();
    session.write_at(0, &data).unwrap();
    let recorded = seen.lock().unwrap_or_else(|e| e.into_inner()).clone();
    assert!(
        recorded
            .iter()
            .any(|sample| matches!(sample, Some(value) if *value > 0.0)),
        "expected positive live bandwidth hint, got {recorded:?}"
    );
    assert_eq!(&gateway.data()[..data.len()], data.as_slice());
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn read_decode_corruption_terminates_fixed_and_spares_other_session() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let keeper = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(410), codec.clone()))
        .unwrap();
    let fixed = runtime
        .open_session(fixed_request(&gateway, 411, codec))
        .unwrap();
    let fixed_wire = fixed.diagnostic_snapshot().wire_session_id.unwrap();
    gateway.set_read_body_override(Some(vec![]));
    let mut buffer = [0u8; 32];
    let error = fixed.read_at(0, &mut buffer).unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert_eq!(fixed.status().lifecycle, SessionLifecycleState::Terminal);
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(session, reason)| *session == fixed_wire && *reason == 6)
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
    assert_eq!(keeper.status().lifecycle, SessionLifecycleState::Ready);
    assert_eq!(runtime.connection_count(), 1);
    assert_eq!(runtime.endpoint_count(), 1);
    gateway.set_read_body_override(None);
    let payload = vec![0x42u8; 1024];
    keeper.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    keeper.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);
    keeper.close().unwrap();
    runtime.close_all();
}

#[test]
fn session_corruption_recovers_auto_on_same_connection_and_never_retries_write() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let keeper = runtime
        .open_session(fixed_request(&gateway, 420, codec.clone()))
        .unwrap();
    let auto = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(421), codec))
        .unwrap();
    let old_wire = auto.diagnostic_snapshot().wire_session_id.unwrap();
    gateway.set_read_body_override(Some(vec![]));
    let mut buffer = [0u8; 32];
    let error = auto.read_at(0, &mut buffer).unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert_ne!(auto.status().lifecycle, SessionLifecycleState::Terminal);
    gateway.set_read_body_override(None);
    assert!(wait_until(Duration::from_secs(3), || {
        auto.status().lifecycle == SessionLifecycleState::Ready
            && auto.diagnostic_snapshot().wire_session_id != Some(old_wire)
            && gateway.open_count() >= 2
    }));
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(session, reason)| *session == old_wire && *reason == 6)
    }));
    assert_eq!(runtime.connection_count(), 1);
    assert_eq!(runtime.endpoint_count(), 1);
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    assert_eq!(keeper.status().lifecycle, SessionLifecycleState::Ready);
    let payload = vec![0x7Au8; 1024];
    keeper.write_at(0, &payload).unwrap();
    let mut out = vec![0u8; payload.len()];
    keeper.read_at(0, &mut out).unwrap();
    assert_eq!(out, payload);

    let wire_before_write = auto.diagnostic_snapshot().wire_session_id.unwrap();
    gateway.set_write_body_override(Some(vec![1]));
    let before_writes = gateway.write_request_count();
    let error = auto.write_at(0, &[1u8, 2, 3]).unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert_eq!(gateway.write_request_count(), before_writes + 1);
    gateway.set_write_body_override(None);
    assert!(wait_until(Duration::from_secs(3), || {
        auto.status().lifecycle == SessionLifecycleState::Ready
            && auto.diagnostic_snapshot().wire_session_id != Some(wire_before_write)
    }));
    assert_eq!(runtime.connection_count(), 1);
    let payload2 = vec![0x55u8; 512];
    auto.write_at(0, &payload2).unwrap();
    let mut out2 = vec![0u8; payload2.len()];
    auto.read_at(0, &mut out2).unwrap();
    assert_eq!(out2, payload2);
    keeper.close().unwrap();
    auto.close().unwrap();
    runtime.close_all();
}

#[test]
fn write_corruption_terminates_fixed_without_retry() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let fixed = runtime
        .open_session(fixed_request(&gateway, 425, codec))
        .unwrap();
    let fixed_wire = fixed.diagnostic_snapshot().wire_session_id.unwrap();
    gateway.set_write_body_override(Some(vec![9]));
    let before = gateway.write_request_count();
    let error = fixed.write_at(0, &[1u8, 2, 3, 4]).unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert_eq!(gateway.write_request_count(), before + 1);
    assert_eq!(fixed.status().lifecycle, SessionLifecycleState::Terminal);
    assert!(wait_until(Duration::from_secs(2), || {
        gateway
            .close_notice_reasons()
            .iter()
            .any(|(session, reason)| *session == fixed_wire && *reason == 6)
    }));
    runtime.close_all();
}

#[test]
fn local_codec_errors_do_not_disconnect_or_send_close_notice() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let runtime = test_runtime();
    let (events, handler) = collect_events();
    runtime.set_event_handler(handler);
    let failing = Arc::new(FailingEncodeCodec);
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(520), failing))
        .unwrap();
    let error = session.write_at(0, &[1u8; 1024]).unwrap_err();
    assert!(
        matches!(error, NetworkClientError::InvalidIo(_)),
        "{error:?}"
    );
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);
    assert_eq!(runtime.connection_count(), 1);
    assert!(gateway.close_notice_reasons().is_empty());
    session.refresh_compact().unwrap();
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);

    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let other = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(521), codec.clone()))
        .unwrap();
    codec.set_versions(vec![1, 2]);
    let error = other.refresh_compact().unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    assert_eq!(other.status().lifecycle, SessionLifecycleState::Ready);
    assert_eq!(runtime.connection_count(), 1);
    assert!(gateway.close_notice_reasons().is_empty());
    codec.set_versions(vec![0, 1]);
    other.refresh_compact().unwrap();
    assert_eq!(
        event_count(&events, |event| matches!(
            event,
            NetworkRuntimeEvent::SessionTerminal { .. }
        )),
        0
    );
    other.close().unwrap();
    session.close().unwrap();
    runtime.close_all();
}

#[test]
fn first_chunk_error_stops_batch_dispatch() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        4 * 1024 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1]));
    let session = runtime
        .open_session(fixed_request(&gateway, 630, codec))
        .unwrap();
    let total = 16 * 64 * 1024;
    let before_reads = gateway.read_request_count();
    gateway.set_read_status(Some(0x1304));
    let mut buffer = vec![0u8; total];
    let error = session.read_at(0, &mut buffer).unwrap_err();
    assert_eq!(error, NetworkClientError::IoFailed);
    let dispatched = gateway.read_request_count() - before_reads;
    assert!(
        (1..=8).contains(&dispatched),
        "first error must stop chunk dispatch, saw {dispatched}"
    );
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);
    gateway.set_read_status(None);

    let before_writes = gateway.write_request_count();
    gateway.set_write_body_override(Some(vec![1]));
    let data = vec![0x5Au8; total];
    let error = session.write_at(0, &data).unwrap_err();
    assert!(
        matches!(error, NetworkClientError::Protocol(_)),
        "{error:?}"
    );
    let dispatched = gateway.write_request_count() - before_writes;
    assert!(
        (1..=8).contains(&dispatched),
        "first error must stop write chunk dispatch, saw {dispatched}"
    );
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Terminal);
    runtime.close_all();
}
