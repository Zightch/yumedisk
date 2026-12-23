#![cfg(all(feature = "probe", feature = "test-support"))]

use std::thread;
use std::time::Duration;
use std::time::Instant;

use network_core::SessionCloseReason;
use network_core::probe::ProbeConnection;
use network_core::test_support::MockGateway;
use network_core::test_support::MockGatewayConfig;

#[test]
fn probe_connection_auth_open_renegotiate_resume_describe_close() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let connection = ProbeConnection::connect(gateway.server_url()).unwrap();
    assert!(connection.is_connected());
    assert_eq!(connection.phase_name(), "connected");
    let grant = connection.authenticate(gateway.claim_code()).unwrap();
    assert_eq!(grant.disk_id(), "ABCDEFGHIJKLMNOP");
    assert!(grant.auth_id() > 0);
    let session = connection.open_session(&grant).unwrap();
    assert_eq!(
        session.session_id(),
        gateway.last_wire_session_id().unwrap()
    );
    let renegotiated = connection.renegotiate_compact(&session, &[0, 2]).unwrap();
    assert_eq!(renegotiated.selected_version, 2);
    connection.resume(&session).unwrap();
    let metadata = connection.describe(&session).unwrap();
    assert_eq!(metadata.disk_size_bytes, 64 * 1024);
    connection
        .close_session(&session, SessionCloseReason::NormalClose)
        .unwrap();
    let deadline = Instant::now() + Duration::from_secs(2);
    while !gateway
        .close_notice_reasons()
        .iter()
        .any(|(session_id, reason)| *session_id == session.session_id() && *reason == 5)
    {
        assert!(Instant::now() < deadline, "close notice not observed");
        thread::sleep(Duration::from_millis(5));
    }
    connection.close_connection();
    assert!(!connection.is_connected());
    assert_eq!(connection.phase_name(), "closed");
    let snapshot = connection.connection_diagnostic_snapshot();
    assert!(snapshot.lifecycle_closed);
}

#[test]
fn probe_sessions_use_independent_owners_and_pause_validates_body() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 64 * 1024, false)).unwrap();
    let connection = ProbeConnection::connect(gateway.server_url()).unwrap();
    let grant_1 = connection.authenticate(gateway.claim_code()).unwrap();
    let session_1 = connection.open_session(&grant_1).unwrap();
    let grant_2 = connection.authenticate(gateway.claim_code()).unwrap();
    let session_2 = connection.open_session(&grant_2).unwrap();
    assert_ne!(session_1.session_id(), session_2.session_id());
    let metadata = connection.describe(&session_2).unwrap();
    assert_eq!(metadata.disk_size_bytes, 64 * 1024);

    connection.resume(&session_1).unwrap();
    gateway.set_pause_body_override(Some(vec![1]));
    let error = connection.pause(&session_1).unwrap_err();
    assert!(matches!(
        error,
        network_core::NetworkClientError::Protocol(_)
    ));
    gateway.set_pause_body_override(None);

    connection
        .close_session(&session_1, SessionCloseReason::NormalClose)
        .unwrap();
    let deadline = Instant::now() + Duration::from_secs(2);
    while !gateway
        .close_notice_reasons()
        .iter()
        .any(|(session_id, reason)| *session_id == session_1.session_id() && *reason == 5)
    {
        assert!(Instant::now() < deadline, "close notice not observed");
        thread::sleep(Duration::from_millis(5));
    }
    let metadata = connection.describe(&session_2).unwrap();
    assert_eq!(metadata.disk_size_bytes, 64 * 1024);
    connection
        .close_session(&session_2, SessionCloseReason::NormalClose)
        .unwrap();
    connection.close_connection();
}
