use std::sync::Arc;
use std::sync::Mutex;

use network_core::client::AuthGrant;
use network_core::client::ConnectionAuthenticator;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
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
    let span = yddr_product::start_operation(
        yddr::EventPriority::Normal,
        yddr::RuntimePoint::new(
            yddr::runtime_boundary::CONNECTION_LIFECYCLE,
            yddr_product::connection_action::ACQUIRE,
        ),
        None,
    );
    let result = (|| {
        let action = {
            let mut network_client = lock_network_client(network_client_mutex);
            network_client.begin_acquire_connection(server_url)?
        };

        match action {
            ConnectionAcquireAction::Ready(connection) => Ok(connection),
            ConnectionAcquireAction::Connect(connect_action) => connect_action.connect(),
            ConnectionAcquireAction::Wait(wait_action) => {
                if let Some(connection) = wait_action.wait() {
                    Ok(connection)
                } else {
                    Err(NetworkClientError::Transport(
                        "connection-acquire-timeout".to_string(),
                    ))
                }
            }
        }
    })();
    yddr_product::finish_network_operation(span, &result);
    result
}

pub fn authenticate(
    connection: Arc<GatewayConnection>,
    claim_code: &str,
) -> Result<AuthGrant, NetworkClientError> {
    let span = yddr_product::start_operation(
        yddr::EventPriority::Normal,
        yddr::RuntimePoint::new(
            yddr::runtime_boundary::CONNECTION_LIFECYCLE,
            yddr_product::connection_action::AUTHENTICATE,
        ),
        None,
    );
    let result = ConnectionAuthenticator::new(connection).authenticate(claim_code);
    yddr_product::finish_network_operation(span, &result);
    result
}

pub fn open_session(
    connection: Arc<GatewayConnection>,
    grant: &AuthGrant,
    runtime_config: NetworkRuntimeConfig,
) -> Result<DiskSession, NetworkClientError> {
    let span = yddr_product::start_operation(
        yddr::EventPriority::Normal,
        yddr::RuntimePoint::new(
            yddr::runtime_boundary::SESSION_LIFECYCLE,
            yddr_product::session_action::OPEN,
        ),
        None,
    );
    let result = (|| {
        let session_id = SessionOpener::new(Arc::clone(&connection)).open(grant)?;
        DiskSession::new(
            connection,
            session_id,
            NetworkRuntimeConfigHandle::new(runtime_config),
        )
    })();
    yddr_product::finish_network_operation(span, &result);
    result
}

pub fn describe_session(
    connection: Arc<GatewayConnection>,
    session_id: u64,
) -> Result<SessionMetadata, NetworkClientError> {
    let span = yddr_product::start_operation(
        yddr::EventPriority::Normal,
        yddr::RuntimePoint::new(
            yddr::runtime_boundary::SESSION_LIFECYCLE,
            yddr_product::session_action::DESCRIBE,
        ),
        Some(session_id),
    );
    let result = SessionDescriber::new(connection).describe(session_id);
    yddr_product::finish_network_operation(span, &result);
    result
}
