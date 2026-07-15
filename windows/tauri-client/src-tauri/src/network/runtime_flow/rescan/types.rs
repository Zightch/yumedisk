use std::cmp::Ordering;

use network_core::client::SessionMetadata;

use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::OpenedNetworkDiskSession;

#[derive(Debug, Clone)]
pub(super) struct NetworkRescanTask {
    pub(super) local_disk_id: String,
    pub(super) server_addr: String,
    pub(super) require_tls: Option<bool>,
    pub(super) remote_disk_id: String,
    pub(super) auth_material: String,
    pub(super) compression_enabled: bool,
    pub(super) was_mounted: bool,
}

#[derive(Debug, Clone)]
pub(crate) struct NetworkRescanServerPlan {
    pub(super) server_addr: String,
    pub(super) tasks: Vec<NetworkRescanTask>,
}

#[derive(Debug, Clone)]
pub(crate) struct NetworkRescanServerResolution {
    pub(super) server_addr: String,
    pub(super) actions: Vec<NetworkResolvedAction>,
}

#[derive(Debug, Clone)]
pub(crate) enum NetworkRescanPlanUpdate {
    Progress(NetworkRescanServerResolution),
    Finished(NetworkRescanServerResolution),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum CandidateSource {
    Existing,
    Fresh,
}

#[derive(Debug, Clone)]
pub(super) struct PendingSessionCleanup {
    pub(super) opened_session: OpenedNetworkDiskSession,
    pub(super) remove_from_state: bool,
}

#[derive(Debug, Clone)]
pub(super) struct NetworkRescanCandidate {
    pub(super) task: NetworkRescanTask,
    pub(super) opened_session: OpenedNetworkDiskSession,
    pub(super) source: CandidateSource,
    pub(super) stale_opened_session: Option<OpenedNetworkDiskSession>,
}

#[derive(Debug, Clone)]
pub(super) struct NetworkRescanFailure {
    pub(super) task: NetworkRescanTask,
    pub(super) reason: &'static str,
    pub(super) stale_opened_session: Option<OpenedNetworkDiskSession>,
}

#[derive(Debug, Clone)]
pub(super) enum NetworkRescanObservation {
    Candidate(NetworkRescanCandidate),
    Failure(NetworkRescanFailure),
}

#[derive(Debug, Clone)]
pub(super) enum NetworkRescanCommitResult {
    RefreshMounted {
        metadata: SessionMetadata,
    },
    SetUnmounted {
        metadata: SessionMetadata,
        session_to_insert: Option<OpenedNetworkDiskSession>,
    },
    Invalid {
        reason: &'static str,
    },
}

#[derive(Debug, Clone)]
pub(super) struct NetworkResolvedAction {
    pub(super) task: NetworkRescanTask,
    pub(super) result: NetworkRescanCommitResult,
    pub(super) sessions_to_cleanup: Vec<PendingSessionCleanup>,
}

impl NetworkRescanTask {
    pub(super) fn key(&self) -> NetworkDiskKey {
        NetworkDiskKey::new(self.server_addr.clone(), self.remote_disk_id.clone())
    }
}

pub(super) fn compare_local_disk_id(left: &str, right: &str) -> Ordering {
    match (
        parse_local_disk_id_number(left),
        parse_local_disk_id_number(right),
    ) {
        (Some(left_number), Some(right_number)) => {
            left_number.cmp(&right_number).then_with(|| left.cmp(right))
        }
        _ => left.cmp(right),
    }
}

fn parse_local_disk_id_number(local_disk_id: &str) -> Option<u64> {
    local_disk_id.strip_prefix("disk-")?.parse::<u64>().ok()
}
