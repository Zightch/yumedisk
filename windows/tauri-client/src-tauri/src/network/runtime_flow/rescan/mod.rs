mod commit;
mod observe;
mod plan;
mod resolve;
#[cfg(test)]
mod tests;
mod types;

use std::sync::Mutex;

use backend_rust::BackendContext;

use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

pub(crate) use commit::commit_network_rescan_resolution;
pub(crate) use commit::commit_runtime_rescan_resolution_runtime_only;
pub(crate) use commit::finalize_network_rescan_resolution_sessions;
pub(crate) use plan::collect_network_rescan_plans;
pub(crate) use resolve::resolve_network_rescan_plan_updates;
pub(crate) use resolve::resolve_network_rescan_plan;
pub(crate) use types::NetworkRescanPlanUpdate;

pub fn rescan_network_runtimes(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) {
    let plans = collect_network_rescan_plans(runtime_store);

    for plan in plans {
        let resolution = resolve_network_rescan_plan(network_client_mutex, &plan);
        commit_network_rescan_resolution(backend, runtime_store, network_client_mutex, resolution);
    }
}
