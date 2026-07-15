use crate::api_error::ApiError;
use crate::network::NETWORK_TLS_POLICY_UNDECIDED_REASON;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::NetworkServerTlsPolicyStatus;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct NetworkServerTlsPolicyView {
    pub require_tls: bool,
    pub existing_policy: bool,
    pub undecided: bool,
}

pub(crate) fn describe_network_server_tls_policy(
    runtime_store: &DiskRuntimeStore,
    server_addr: &str,
) -> NetworkServerTlsPolicyView {
    match runtime_store.network_server_tls_policy_status(server_addr) {
        NetworkServerTlsPolicyStatus::Decided { require_tls } => NetworkServerTlsPolicyView {
            require_tls,
            existing_policy: true,
            undecided: false,
        },
        NetworkServerTlsPolicyStatus::Undecided => NetworkServerTlsPolicyView {
            require_tls: true,
            existing_policy: false,
            undecided: true,
        },
        NetworkServerTlsPolicyStatus::Absent => NetworkServerTlsPolicyView {
            require_tls: true,
            existing_policy: false,
            undecided: false,
        },
    }
}

pub(crate) fn resolve_network_server_require_tls(
    runtime_store: &DiskRuntimeStore,
    server_addr: &str,
    requested_require_tls: bool,
) -> Result<bool, ApiError> {
    match runtime_store.network_server_tls_policy_status(server_addr) {
        NetworkServerTlsPolicyStatus::Decided { require_tls } => Ok(require_tls),
        NetworkServerTlsPolicyStatus::Undecided => {
            Err(network_server_tls_policy_undecided_error(server_addr))
        }
        NetworkServerTlsPolicyStatus::Absent => Ok(requested_require_tls),
    }
}

pub(crate) fn network_server_tls_policy_undecided_error(server_addr: &str) -> ApiError {
    ApiError::new(
        "network-server-tls-policy-undecided",
        NETWORK_TLS_POLICY_UNDECIDED_REASON,
        Some(server_addr.to_string()),
    )
}
