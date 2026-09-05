mod commit;
mod observe;
mod plan;
mod resolve;
#[cfg(test)]
mod tests;
mod types;

#[cfg(test)]
use std::sync::Mutex;

#[cfg(test)]
use backend_rust::BackendContext;

#[cfg(test)]
use crate::state::disk_runtime::DiskRuntimeStore;
#[cfg(test)]
use crate::state::network_client::NetworkClientState;

#[cfg(test)]
pub(crate) use commit::commit_network_rescan_resolution;
pub(crate) use commit::commit_runtime_rescan_resolution_runtime_only;
pub(crate) use commit::finalize_network_rescan_resolution_sessions;
pub(crate) use plan::collect_network_rescan_plans;
pub(crate) use plan::finish_network_rescan_plan_reservations;
pub(crate) use resolve::resolve_network_rescan_plan;
pub(crate) use types::NetworkRescanServerPlan;
pub(crate) use types::NetworkRescanServerResolution;

#[cfg(test)]
pub fn rescan_network_runtimes(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) {
    let plans = collect_network_rescan_plans(runtime_store, network_client_mutex);

    for plan in plans {
        let resolution = resolve_network_rescan_plan(network_client_mutex, &plan);
        commit_network_rescan_resolution(backend, runtime_store, network_client_mutex, resolution);
        finish_network_rescan_plan_reservations(network_client_mutex, std::slice::from_ref(&plan));
    }
}
