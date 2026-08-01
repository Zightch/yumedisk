use std::sync::Mutex;

use network_core::client::NetworkClientError;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::ServerUrl;

use super::types::CandidateSource;
use super::types::NetworkRescanCandidate;
use super::types::NetworkRescanFailure;
use super::types::NetworkRescanObservation;
use super::types::NetworkRescanTask;
use crate::network::NETWORK_AUTH_FAILED_REASON;
use crate::network::NETWORK_AUTH_MISMATCH_REASON;
use crate::network::NETWORK_CONNECTION_UNAVAILABLE_REASON;
use crate::network::NETWORK_METADATA_FAILED_REASON;
use crate::network::NETWORK_OPEN_FAILED_REASON;
use crate::network::cleanup;
use crate::network::gateway_ops;
use crate::network::lock_network_client;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::OpenedNetworkDiskSession;

pub(super) struct TaskObservationResult {
    pub(super) observation: NetworkRescanObservation,
    pub(super) server_connection_failed: bool,
}

pub(super) fn collect_server_observations(
    network_client_mutex: &Mutex<NetworkClientState>,
    tasks: &[NetworkRescanTask],
) -> Vec<NetworkRescanObservation> {
    let mut server_connection_failed = false;
    tasks
        .iter()
        .cloned()
        .map(|task| {
            let result = collect_task_observation_for_server(
                network_client_mutex,
                task,
                server_connection_failed,
            );
            server_connection_failed |= result.server_connection_failed;
            result.observation
        })
        .collect()
}

pub(super) fn collect_task_observation_for_server(
    network_client_mutex: &Mutex<NetworkClientState>,
    task: NetworkRescanTask,
    server_connection_failed: bool,
) -> TaskObservationResult {
    let key = task.key();
    let existing_opened_session = {
        let network_client = lock_network_client(network_client_mutex);
        network_client.opened_session(&key)
    };

    if let Some(opened_session) = existing_opened_session.clone() {
        if opened_session.session.ensure_usable().is_ok() {
            return TaskObservationResult {
                observation: NetworkRescanObservation::Candidate(NetworkRescanCandidate {
                    task,
                    opened_session,
                    source: CandidateSource::Existing,
                    stale_opened_session: None,
                }),
                server_connection_failed: false,
            };
        }
    }

    let stale_opened_session =
        existing_opened_session.filter(|session| session.session.ensure_usable().is_err());

    let server_url = match ServerUrl::parse(&task.server_url) {
        Ok(server_url) => server_url,
        Err(_) => {
            return failed_task(
                task,
                NETWORK_CONNECTION_UNAVAILABLE_REASON,
                stale_opened_session,
                true,
            );
        }
    };

    if server_connection_failed {
        return failed_task(
            task,
            NETWORK_CONNECTION_UNAVAILABLE_REASON,
            stale_opened_session,
            true,
        );
    }

    let connection = match gateway_ops::acquire_connection(network_client_mutex, &server_url) {
        Ok(connection) => connection,
        Err(_) => {
            return failed_task(
                task,
                NETWORK_CONNECTION_UNAVAILABLE_REASON,
                stale_opened_session,
                true,
            );
        }
    };

    let auth = match gateway_ops::authenticate(connection.clone(), &task.auth_material) {
        Ok(auth) => auth,
        Err(error) => {
            return failed_task(
                task,
                NETWORK_AUTH_FAILED_REASON,
                stale_opened_session,
                is_server_connection_failure(&error),
            );
        }
    };

    if auth.disk_id() != task.remote_disk_id {
        let _ = connection.discard_auth_grant(auth.auth_id());
        return failed_task(
            task,
            NETWORK_AUTH_MISMATCH_REASON,
            stale_opened_session,
            false,
        );
    }

    let session = match gateway_ops::open_session(
        connection.clone(),
        &auth,
        NetworkRuntimeConfig {
            compression_enabled: task.compression_enabled,
        },
    ) {
        Ok(session) => session,
        Err(error) => {
            return failed_task(
                task,
                NETWORK_OPEN_FAILED_REASON,
                stale_opened_session,
                is_server_connection_failure(&error),
            );
        }
    };

    let metadata = match gateway_ops::describe_session(connection, session.session_id()) {
        Ok(metadata) => metadata,
        Err(error) => {
            let _ = cleanup::close_session_for_cleanup(&session);
            let mut network_client = lock_network_client(network_client_mutex);
            network_client.release_connection_after_session_close(&task.server_url);
            return failed_task(
                task,
                NETWORK_METADATA_FAILED_REASON,
                stale_opened_session,
                is_server_connection_failure(&error),
            );
        }
    };

    TaskObservationResult {
        observation: NetworkRescanObservation::Candidate(NetworkRescanCandidate {
            task: task.clone(),
            opened_session: OpenedNetworkDiskSession {
                key,
                session,
                metadata,
            },
            source: CandidateSource::Fresh,
            stale_opened_session,
        }),
        server_connection_failed: false,
    }
}

fn failed_task(
    task: NetworkRescanTask,
    reason: &'static str,
    stale_opened_session: Option<OpenedNetworkDiskSession>,
    server_connection_failed: bool,
) -> TaskObservationResult {
    TaskObservationResult {
        observation: NetworkRescanObservation::Failure(NetworkRescanFailure {
            task,
            reason,
            stale_opened_session,
        }),
        server_connection_failed,
    }
}

fn is_server_connection_failure(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::SessionUnavailable | NetworkClientError::Transport(_)
    )
}
