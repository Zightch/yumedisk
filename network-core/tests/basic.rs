#![cfg(feature = "test-support")]

use std::sync::Arc;

use network_core::LogicalSessionId;
use network_core::SessionLifecycleState;
use network_core::test_support::MockGateway;
use network_core::test_support::MockGatewayConfig;
use network_core::test_support::TestCodec;
use network_core::test_support::test_runtime;

#[test]
fn open_read_write_close_roundtrip() {
    let gateway = MockGateway::start(MockGatewayConfig::new(
        "ABCDEFGHIJKLMNOP",
        1024 * 1024,
        false,
    ))
    .unwrap();
    let runtime = test_runtime();
    let codec = Arc::new(TestCodec::new(vec![0, 1, 2, 3]));
    let session = runtime
        .open_session(gateway.open_request(LogicalSessionId::new(1), codec))
        .unwrap();
    assert_eq!(session.remote_disk_id(), "ABCDEFGHIJKLMNOP");
    assert_eq!(session.metadata().disk_size_bytes, 1024 * 1024);
    assert_eq!(session.status().lifecycle, SessionLifecycleState::Ready);
    assert!(session.status().connection_available);

    let data: Vec<u8> = (0..10_000).map(|index| (index % 251) as u8).collect();
    session.write_at(1234, &data).unwrap();
    assert_eq!(&gateway.data()[1234..1234 + data.len()], data.as_slice());
    let mut buffer = vec![0u8; data.len()];
    session.read_at(1234, &mut buffer).unwrap();
    assert_eq!(buffer, data);

    session.close().unwrap();
    assert!(matches!(
        session.status().lifecycle,
        SessionLifecycleState::Closed
    ));
    let mut observed = false;
    for _ in 0..100 {
        if gateway
            .close_notice_reasons()
            .iter()
            .any(|(session_id, reason)| *session_id == 1 && *reason == 5)
        {
            observed = true;
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(10));
    }
    assert!(observed);
    runtime.close_all();
}
