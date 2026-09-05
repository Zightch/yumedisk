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
use crate::network::lock_network_client;
use crate::network::session_ops;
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

    if let Some(opened_session) = existing_opened_session.clone()
        && (opened_session.session.is_reconnecting()
            || opened_session.session.try_ensure_usable().is_ok()
            || (opened_session.session.runtime().is_some()
                && !opened_session.session.is_terminal()))
    {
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

    let stale_opened_session = existing_opened_session.filter(|session| {
        !session.session.is_reconnecting() && session.session.try_ensure_usable().is_err()
    });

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

    let opened = match session_ops::open_session_one_shot(
        network_client_mutex,
        server_url,
        &task.auth_material,
        NetworkRuntimeConfig {
            compression_enabled: task.compression_enabled,
        },
    ) {
        Ok(opened) => opened,
        Err(error) => {
            return failed_task(
                task,
                NETWORK_AUTH_FAILED_REASON,
                stale_opened_session,
                is_server_connection_failure(&error),
            );
        }
    };

    if opened.disk_id != task.remote_disk_id {
        session_ops::unregister_session(network_client_mutex, opened.logical_session_id);
        return failed_task(
            task,
            NETWORK_AUTH_MISMATCH_REASON,
            stale_opened_session,
            false,
        );
    }

    TaskObservationResult {
        observation: NetworkRescanObservation::Candidate(NetworkRescanCandidate {
            task: task.clone(),
            opened_session: OpenedNetworkDiskSession {
                logical_session_id: opened.logical_session_id,
                key,
                session: opened.session,
                metadata: opened.metadata,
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
