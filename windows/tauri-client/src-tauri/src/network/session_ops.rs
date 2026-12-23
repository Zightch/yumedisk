use std::sync::Arc;
use std::sync::Mutex;

use compact::CompactSession;
use host_media::CompactCodec;
use network_core::AuthCredentials;
use network_core::DiskSession;
use network_core::EndpointLease;
use network_core::LogicalSessionId;
use network_core::NetworkClientError;
use network_core::NetworkRuntime;
use network_core::NetworkSessionRequest;
use network_core::ReconnectPolicy;
use network_core::ServerUrl;
use network_core::SessionMetadata;

use crate::state::network_client::NetworkClientState;

use super::lock_network_client;

#[derive(Debug, Clone)]
pub struct OpenedNetworkSession {
    pub logical_session_id: LogicalSessionId,
    pub disk_id: String,
    pub session: DiskSession,
    pub metadata: SessionMetadata,
    pub compact: Arc<CompactSession>,
}

pub fn test_connection(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &ServerUrl,
) -> Result<(), NetworkClientError> {
    acquire_endpoint(network_client_mutex, server_url)
}

pub fn acquire_endpoint(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &ServerUrl,
) -> Result<(), NetworkClientError> {
    acquire_endpoint_lease(network_client_mutex, server_url).map(|_| ())
}

pub fn acquire_endpoint_lease(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &ServerUrl,
) -> Result<EndpointLease, NetworkClientError> {
    let runtime: NetworkRuntime = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.runtime()
    };
    runtime.acquire_endpoint(server_url)
}

pub fn open_session(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: ServerUrl,
    claim_code: &str,
    compression_enabled: bool,
) -> Result<OpenedNetworkSession, NetworkClientError> {
    let credentials = AuthCredentials::from_claim_code(claim_code)?;
    let (runtime, logical_session_id) = {
        let mut network_client = lock_network_client(network_client_mutex);
        (
            network_client.runtime(),
            network_client.allocate_logical_session_id(),
        )
    };
    let compact = Arc::new(CompactSession::new(false, compression_enabled));
    let codec = Arc::new(CompactCodec::new(Arc::clone(&compact)));
    let request = NetworkSessionRequest {
        logical_session_id,
        server_url,
        credentials,
        reconnect: ReconnectPolicy::Auto,
        codec,
    };
    let session = runtime.open_session(request)?;
    let metadata = session.metadata();
    let disk_id = session.remote_disk_id().to_string();
    Ok(OpenedNetworkSession {
        logical_session_id,
        disk_id,
        session,
        metadata,
        compact,
    })
}

/// 让已打开的会话收敛到磁盘当前的 cache/压缩档。共享 compact 句柄更新后，
/// 只有目标版本与会话当前版本不同才发起一轮 refresh_compact。
pub(crate) fn renegotiate_compact_profile(
    session: &DiskSession,
    compact: &CompactSession,
    cache_enabled: bool,
    compression_enabled: bool,
) -> Result<(), NetworkClientError> {
    compact.set_cache_enabled(cache_enabled);
    compact.set_compression_enabled(compression_enabled);
    let target = *compact.advertised_versions().last().unwrap_or(&0);
    if session.compact_version() == Some(target) {
        return Ok(());
    }
    session.refresh_compact()
}

#[cfg(test)]
mod tests {
    use std::sync::Mutex;

    use crate::network::test_support::start_default_gateway;
    use crate::state::network_client::NetworkClientState;

    use super::acquire_endpoint_lease;
    use super::open_session;
    use super::renegotiate_compact_profile;

    const TEST_DISK_ID: &str = "ABCDEFGHIJKLMNOP";

    #[test]
    fn renegotiate_updates_the_shared_compact_handle_and_refreshes_only_on_change() {
        let gateway = start_default_gateway(TEST_DISK_ID, 4096, false);
        let network_client_mutex = Mutex::new(NetworkClientState::default());
        let opened = open_session(
            &network_client_mutex,
            gateway.server_url().clone(),
            gateway.claim_code(),
            false,
        )
        .expect("session should open");
        assert_eq!(opened.compact.advertised_versions(), vec![0]);
        assert_eq!(opened.session.compact_version(), Some(0));

        renegotiate_compact_profile(&opened.session, &opened.compact, true, true)
            .expect("renegotiate should succeed");
        assert_eq!(opened.compact.advertised_versions(), vec![0, 1, 2, 3]);
        assert!(opened.compact.cache_enabled());
        assert!(opened.compact.compression_enabled());
        assert_eq!(opened.session.compact_version(), Some(3));

        let describes_before = gateway.describe_count();
        renegotiate_compact_profile(&opened.session, &opened.compact, true, true)
            .expect("same target should skip refresh");
        assert_eq!(opened.session.compact_version(), Some(3));
        assert_eq!(gateway.describe_count(), describes_before);

        renegotiate_compact_profile(&opened.session, &opened.compact, false, true)
            .expect("cache downgrade should renegotiate");
        assert_eq!(opened.compact.advertised_versions(), vec![0, 1, 2]);
        assert_eq!(opened.session.compact_version(), Some(2));

        renegotiate_compact_profile(&opened.session, &opened.compact, false, false)
            .expect("compression off should renegotiate");
        assert_eq!(opened.compact.advertised_versions(), vec![0]);
        assert_eq!(opened.session.compact_version(), Some(0));
        opened.session.close().expect("session should close");
    }

    #[test]
    fn endpoint_lease_is_released_on_drop_and_closing_one_session_keeps_the_other() {
        let gateway = start_default_gateway(TEST_DISK_ID, 4096, false);
        let network_client_mutex = Mutex::new(NetworkClientState::default());

        let lease = acquire_endpoint_lease(&network_client_mutex, gateway.server_url())
            .expect("endpoint lease should acquire");
        assert_eq!(lease.server_url(), gateway.server_url());
        {
            let network_client = network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned");
            let runtime = network_client.runtime();
            assert_eq!(runtime.endpoint_count(), 1);
            assert_eq!(runtime.connection_count(), 1);
        }
        drop(lease);
        {
            let network_client = network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned");
            let runtime = network_client.runtime();
            assert_eq!(runtime.endpoint_count(), 0);
            assert_eq!(runtime.connection_count(), 0);
        }

        let first = open_session(
            &network_client_mutex,
            gateway.server_url().clone(),
            gateway.claim_code(),
            false,
        )
        .expect("first session should open");
        let second = open_session(
            &network_client_mutex,
            gateway.server_url().clone(),
            gateway.claim_code(),
            false,
        )
        .expect("second session should open");
        first.session.close().expect("first session should close");
        first.session.close().expect("close should be idempotent");
        assert!(first.session.ensure_usable().is_err());
        assert!(second.session.ensure_usable().is_ok());
        {
            let network_client = network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned");
            let runtime = network_client.runtime();
            assert_eq!(runtime.endpoint_count(), 1);
            assert_eq!(runtime.connection_count(), 1);
        }
        second.session.close().expect("second session should close");
        {
            let network_client = network_client_mutex
                .lock()
                .expect("network client mutex should not be poisoned");
            let runtime = network_client.runtime();
            assert_eq!(runtime.endpoint_count(), 0);
            assert_eq!(runtime.connection_count(), 0);
        }
    }
}
