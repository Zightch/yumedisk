use std::sync::Arc;
use std::sync::Mutex;

use network_core::client::AuthCredentials;
use network_core::client::AuthGrant;
use network_core::client::ConnectionAuthenticator;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::GatewayRuntime;
use network_core::client::NetworkClientError;
use network_core::client::SessionDescriber;
use network_core::client::SessionMetadata;
use network_core::client::SessionOpener;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::config::ServerUrl;

use crate::state::network_client::ConnectionAcquireAction;
use crate::state::network_client::NetworkClientState;

use super::lock_network_client;

pub fn acquire_connection(
    network_client_mutex: &Mutex<NetworkClientState>,
    server_url: &ServerUrl,
) -> Result<Arc<GatewayConnection>, NetworkClientError> {
    loop {
        let action = {
            let mut network_client = lock_network_client(network_client_mutex);
            network_client.begin_acquire_connection(server_url)?
        };

        match action {
            ConnectionAcquireAction::Ready(connection) => return Ok(connection),
            ConnectionAcquireAction::Connect(connect_action) => return connect_action.connect(),
            ConnectionAcquireAction::Wait(wait_action) => {
                if let Some(connection) = wait_action.wait() {
                    return Ok(connection);
                }
                return Err(NetworkClientError::Transport(
                    "connection-acquire-timeout".to_string(),
                ));
            }
        }
    }
}

pub fn authenticate(
    network_client_mutex: &Mutex<NetworkClientState>,
    connection: Arc<GatewayConnection>,
    claim_code: &str,
) -> Result<AuthGrant, NetworkClientError> {
    let runtime = runtime_for_connection(network_client_mutex, &connection)?;
    runtime.run_control(|| ConnectionAuthenticator::new(connection).authenticate(claim_code))
}

pub fn open_session(
    network_client_mutex: &Mutex<NetworkClientState>,
    connection: Arc<GatewayConnection>,
    grant: &AuthGrant,
    claim_code: &str,
    runtime_config: NetworkRuntimeConfig,
) -> Result<(DiskSession, SessionMetadata), NetworkClientError> {
    let credentials = AuthCredentials::from_claim_code(claim_code)?;
    if credentials.disk_id() != grant.disk_id() {
        return Err(NetworkClientError::InvalidArgument("claim_code"));
    }
    let runtime = runtime_for_connection(network_client_mutex, &connection)?;
    let (session_id, metadata) = runtime.run_control(|| {
        let session_id = SessionOpener::new(Arc::clone(&connection)).open(grant)?;
        let metadata = match SessionDescriber::new(Arc::clone(&connection)).describe(session_id) {
            Ok(metadata) => metadata,
            Err(error) => {
                if let Ok(cleanup_session) = DiskSession::new(
                    Arc::clone(&connection),
                    session_id,
                    NetworkRuntimeConfigHandle::new(runtime_config),
                ) {
                    let _ = cleanup_session.close();
                }
                return Err(error);
            }
        };
        Ok::<_, NetworkClientError>((session_id, metadata))
    })?;
    let session = DiskSession::new_with_auto_reconnect_in_runtime(
        connection,
        session_id,
        NetworkRuntimeConfigHandle::new(runtime_config),
        credentials,
        metadata,
        runtime,
    )?;
    Ok((session, metadata))
}

fn runtime_for_connection(
    network_client_mutex: &Mutex<NetworkClientState>,
    connection: &Arc<GatewayConnection>,
) -> Result<GatewayRuntime, NetworkClientError> {
    let network_client = lock_network_client(network_client_mutex);
    network_client
        .runtime_for_connection(connection.server_url().as_str(), connection)
        .ok_or(NetworkClientError::InvalidState("connection_runtime"))
}
