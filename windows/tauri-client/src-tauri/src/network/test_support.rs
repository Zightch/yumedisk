//! Test helpers that open real logical sessions against a `MockGateway`.

use std::sync::Arc;
use std::time::Duration;
use std::time::Instant;

use compact::CompactSession;
use host_media::CompactCodec;
use network_core::DiskSession;
use network_core::LogicalSessionId;
use network_core::SessionMetadata;
use network_core::test_support::MockGateway;
use network_core::test_support::MockGatewayConfig;

use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::OpenedNetworkDiskSession;

pub(crate) fn claim_code_for_disk(disk_id: &str) -> String {
    let disk_id = disk_id.chars().take(16).collect::<String>();
    let mut padded = disk_id;
    while padded.len() < 16 {
        padded.push('0');
    }
    format!("{padded}{}", "s".repeat(64))
}

pub(crate) fn start_gateway(
    disk_id: &str,
    claim_code: &str,
    metadata: SessionMetadata,
) -> MockGateway {
    MockGateway::start(MockGatewayConfig::with_claim_code(
        disk_id, claim_code, metadata,
    ))
    .expect("mock gateway should start")
}

pub(crate) fn start_default_gateway(
    disk_id: &str,
    disk_size: u64,
    read_only: bool,
) -> MockGateway {
    MockGateway::start(MockGatewayConfig::new(disk_id, disk_size, read_only))
        .expect("mock gateway should start")
}

#[derive(Clone)]
pub(crate) struct TestOpenedSession {
    pub logical_session_id: LogicalSessionId,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
    pub compact: Arc<CompactSession>,
}

pub(crate) fn open_test_session(
    state: &mut NetworkClientState,
    gateway: &MockGateway,
    compression_enabled: bool,
) -> TestOpenedSession {
    let logical_session_id = state.allocate_logical_session_id();
    let compact = Arc::new(CompactSession::new(false, compression_enabled));
    let codec = Arc::new(CompactCodec::new(Arc::clone(&compact)));
    let session = state
        .runtime()
        .open_session(gateway.open_request(logical_session_id, codec))
        .expect("test session should open");
    let metadata = session.metadata();
    TestOpenedSession {
        logical_session_id,
        session,
        metadata,
        compact,
    }
}

pub(crate) fn opened_disk_session(
    gateway: &MockGateway,
    key: NetworkDiskKey,
    opened: TestOpenedSession,
) -> OpenedNetworkDiskSession {
    let _ = gateway;
    OpenedNetworkDiskSession {
        logical_session_id: opened.logical_session_id,
        key,
        session: opened.session,
        metadata: opened.metadata,
        compact: opened.compact,
    }
}

pub(crate) fn open_opened_session(
    state: &mut NetworkClientState,
    gateway: &MockGateway,
    compression_enabled: bool,
) -> OpenedNetworkDiskSession {
    let key = NetworkDiskKey::new(gateway.server_url().as_str(), gateway.disk_id());
    let opened = open_test_session(state, gateway, compression_enabled);
    opened_disk_session(gateway, key, opened)
}

pub(crate) fn wait_until_reconnecting(session: &DiskSession) {
    let deadline = Instant::now() + Duration::from_secs(3);
    while Instant::now() < deadline {
        if session.status().reconnecting {
            return;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    let status = session.status();
    assert!(
        status.reconnecting,
        "session should enter reconnecting status: {status:?}"
    );
}
