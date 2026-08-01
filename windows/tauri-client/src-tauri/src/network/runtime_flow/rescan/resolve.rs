use std::collections::BTreeMap;
use std::sync::Mutex;

use crate::network::NETWORK_BACKEND_CONFLICT_REASON;
use crate::state::network_client::NetworkClientState;

use super::observe::collect_server_observations;
use super::types::CandidateSource;
use super::types::NetworkRescanCandidate;
use super::types::NetworkRescanCommitResult;
use super::types::NetworkRescanFailure;
use super::types::NetworkRescanObservation;
use super::types::NetworkRescanPlanUpdate;
use super::types::NetworkRescanServerPlan;
use super::types::NetworkRescanServerResolution;
use super::types::NetworkResolvedAction;
use super::types::PendingSessionCleanup;
use super::types::compare_local_disk_id;

pub(crate) fn resolve_network_rescan_plan(
    network_client_mutex: &Mutex<NetworkClientState>,
    plan: &NetworkRescanServerPlan,
) -> NetworkRescanServerResolution {
    let observations = collect_server_observations(network_client_mutex, &plan.tasks);
    let actions = resolve_server_actions(&observations);
    NetworkRescanServerResolution {
        server_url: plan.server_url.clone(),
        actions,
    }
}

pub(crate) fn resolve_network_rescan_plan_updates(
    network_client_mutex: &Mutex<NetworkClientState>,
    plan: &NetworkRescanServerPlan,
) -> Vec<NetworkRescanPlanUpdate> {
    let mut observations = Vec::with_capacity(plan.tasks.len());
    let mut updates = Vec::with_capacity(plan.tasks.len());
    let mut server_connection_failed = false;

    for (index, task) in plan.tasks.iter().cloned().enumerate() {
        let result = super::observe::collect_task_observation_for_server(
            network_client_mutex,
            task,
            server_connection_failed,
        );
        server_connection_failed |= result.server_connection_failed;
        observations.push(result.observation);

        let actions = resolve_server_actions(&observations);
        let resolution = NetworkRescanServerResolution {
            server_url: plan.server_url.clone(),
            actions,
        };

        if index + 1 == plan.tasks.len() {
            updates.push(NetworkRescanPlanUpdate::Finished(resolution));
        } else {
            updates.push(NetworkRescanPlanUpdate::Progress(resolution));
        }
    }

    updates
}

pub(super) fn resolve_server_actions(
    observations: &[NetworkRescanObservation],
) -> Vec<NetworkResolvedAction> {
    let mut failure_actions = Vec::new();
    let mut candidate_groups = BTreeMap::<[u8; 16], Vec<NetworkRescanCandidate>>::new();

    for observation in observations {
        match observation.clone() {
            NetworkRescanObservation::Failure(failure) => {
                failure_actions.push(build_failure_action(failure));
            }
            NetworkRescanObservation::Candidate(candidate) => {
                candidate_groups
                    .entry(candidate.opened_session.metadata.backend_id)
                    .or_default()
                    .push(candidate);
            }
        }
    }

    let mut actions = failure_actions;
    for (_, mut candidates) in candidate_groups {
        candidates.sort_by(|left, right| {
            compare_local_disk_id(&left.task.local_disk_id, &right.task.local_disk_id)
        });

        if candidates.len() == 1 {
            actions.push(build_available_action(
                candidates.pop().expect("single candidate should exist"),
            ));
            continue;
        }

        let winner_local_disk_id = candidates
            .iter()
            .filter(|candidate| candidate.opened_session.metadata.read_only)
            .min_by(|left, right| {
                compare_local_disk_id(&left.task.local_disk_id, &right.task.local_disk_id)
            })
            .map(|candidate| candidate.task.local_disk_id.clone());

        for candidate in candidates {
            let is_winner = winner_local_disk_id
                .as_ref()
                .is_some_and(|local_disk_id| local_disk_id == &candidate.task.local_disk_id);
            if is_winner {
                actions.push(build_available_action(candidate));
            } else {
                actions.push(build_backend_conflict_action(candidate));
            }
        }
    }

    actions.sort_by(|left, right| {
        compare_local_disk_id(&left.task.local_disk_id, &right.task.local_disk_id)
    });
    actions
}

fn build_available_action(candidate: NetworkRescanCandidate) -> NetworkResolvedAction {
    let mut sessions_to_cleanup = Vec::new();
    if let Some(stale_opened_session) = candidate.stale_opened_session {
        sessions_to_cleanup.push(PendingSessionCleanup {
            opened_session: stale_opened_session,
            remove_from_state: true,
        });
    }

    let result = match candidate.source {
        CandidateSource::Existing if candidate.task.was_mounted => {
            NetworkRescanCommitResult::RefreshMounted {
                metadata: candidate.opened_session.metadata,
            }
        }
        CandidateSource::Existing => NetworkRescanCommitResult::SetUnmounted {
            metadata: candidate.opened_session.metadata,
            session_to_insert: None,
        },
        CandidateSource::Fresh => NetworkRescanCommitResult::SetUnmounted {
            metadata: candidate.opened_session.metadata,
            session_to_insert: Some(candidate.opened_session),
        },
    };

    NetworkResolvedAction {
        task: candidate.task,
        result,
        sessions_to_cleanup,
    }
}

fn build_failure_action(failure: NetworkRescanFailure) -> NetworkResolvedAction {
    let mut sessions_to_cleanup = Vec::new();
    if let Some(stale_opened_session) = failure.stale_opened_session {
        sessions_to_cleanup.push(PendingSessionCleanup {
            opened_session: stale_opened_session,
            remove_from_state: true,
        });
    }

    NetworkResolvedAction {
        task: failure.task,
        result: NetworkRescanCommitResult::Invalid {
            reason: failure.reason,
        },
        sessions_to_cleanup,
    }
}

fn build_backend_conflict_action(candidate: NetworkRescanCandidate) -> NetworkResolvedAction {
    let mut sessions_to_cleanup = Vec::new();
    if let Some(stale_opened_session) = candidate.stale_opened_session {
        sessions_to_cleanup.push(PendingSessionCleanup {
            opened_session: stale_opened_session,
            remove_from_state: true,
        });
    }
    sessions_to_cleanup.push(PendingSessionCleanup {
        opened_session: candidate.opened_session,
        remove_from_state: candidate.source == CandidateSource::Existing,
    });

    NetworkResolvedAction {
        task: candidate.task,
        result: NetworkRescanCommitResult::Invalid {
            reason: NETWORK_BACKEND_CONFLICT_REASON,
        },
        sessions_to_cleanup,
    }
}
