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
    open_session_with_mode(
        network_client_mutex,
        server_url,
        claim_code,
        runtime_config,
        false,
    )
}

pub fn open_session_one_shot(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: ServerUrl,
    claim_code: &str,
    runtime_config: NetworkRuntimeConfig,
) -> Result<OpenedNetworkSession, NetworkClientError> {
    open_session_with_mode(
        network_client_mutex,
        server_url,
        claim_code,
        runtime_config,
        true,
    )
}

fn open_session_with_mode(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: ServerUrl,
    claim_code: &str,
    runtime_config: NetworkRuntimeConfig,
    one_shot: bool,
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
        reconnect: if one_shot {
            ReconnectPolicy::Disabled
        } else {
            ReconnectPolicy::Auto
        },
        runtime_config: NetworkRuntimeConfigHandle::new(runtime_config),
    };
    if one_shot {
        runtime.open_session_one_shot(request)
    } else {
        runtime.open_session(request)
    }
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
