use std::sync::Mutex;

use network_core::client::AuthCredentials;
use network_core::client::NetworkClientError;
use network_core::client::NetworkRuntime;
use network_core::client::NetworkSessionRequest;
use network_core::client::OpenedNetworkSession;
use network_core::client::ReconnectPolicy;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::config::ServerUrl;

use crate::state::network_client::NetworkClientState;

use super::lock_network_client;

pub fn test_connection(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &ServerUrl,
) -> Result<(), NetworkClientError> {
    let result = acquire_endpoint(network_client_mutex, server_url);
    release_endpoint_if_idle(network_client_mutex, server_url);
    result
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
) -> Result<network_core::client::AcquiredEndpoint, NetworkClientError> {
    let runtime = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.runtime()
    };
    runtime.acquire_with_setup(server_url, |_| {})
}

pub fn release_endpoint_if_idle(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &ServerUrl,
) -> bool {
    let runtime = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.runtime()
    };
    runtime.release_endpoint_if_idle(&network_core::client::EndpointKey::new(server_url))
}

pub fn open_session(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: ServerUrl,
    claim_code: &str,
    runtime_config: NetworkRuntimeConfig,
) -> Result<OpenedNetworkSession, NetworkClientError> {
    open_session_with_mode(network_client_mutex, server_url, claim_code, runtime_config)
}

fn open_session_with_mode(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: ServerUrl,
    claim_code: &str,
    runtime_config: NetworkRuntimeConfig,
) -> Result<OpenedNetworkSession, NetworkClientError> {
    let credentials = AuthCredentials::from_claim_code(claim_code)?;
    let (runtime, logical_session_id) = {
        let mut network_client = lock_network_client(network_client_mutex);
        (
            network_client.runtime(),
            network_client.allocate_logical_session_id(),
        )
    };
    let request = NetworkSessionRequest {
        logical_session_id,
        server_url,
        credentials,
        reconnect: ReconnectPolicy::Auto,
        runtime_config: NetworkRuntimeConfigHandle::new(runtime_config),
        // 会话在磁盘配置确定之前打开，此时还不知道该盘最终是否开 cache；
        // 按产品默认（cache 关）广告。开 cache 的盘会降级到版本 2。
        compact_versions: network_core::client::compact_versions_for_cache(false),
    };
    runtime.open_session(request)
}

/// 让已打开的会话收敛到磁盘当前的 cache/压缩档。会话打开时只按 cache 关广告，
/// 挂载前或配置变更后用它重协商；已经是目标版本时不再多发一轮控制帧。
pub(crate) fn renegotiate_compact_profile(
    session: &network_core::client::DiskSession,
    cache_enabled: bool,
    compression_enabled: bool,
) -> Result<(), NetworkClientError> {
    let versions = if compression_enabled {
        network_core::client::compact_versions_for_cache(cache_enabled)
    } else {
        vec![network_core::client::VERSION_RAW]
    };
    let target = versions.iter().copied().max().unwrap_or(0);
    if session.session_compact_version() == Some(target) {
        return Ok(());
    }
    session.renegotiate_compact(&versions).map(|_| ())
}

pub fn unregister_session(
    network_client_mutex: &Mutex<NetworkClientState>,
    logical_session_id: network_core::client::LogicalSessionId,
) {
    let runtime: NetworkRuntime = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.runtime()
    };
    runtime.unregister_session(logical_session_id);
}

pub fn ensure_session_ready(
    network_client_mutex: &Mutex<NetworkClientState>,
    logical_session_id: network_core::client::LogicalSessionId,
) -> Result<(), NetworkClientError> {
    let runtime = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.runtime()
    };
    runtime.ensure_session_ready(logical_session_id)
}
