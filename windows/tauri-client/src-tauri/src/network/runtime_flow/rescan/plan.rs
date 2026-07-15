use std::collections::BTreeMap;

use crate::state::disk_runtime::DiskRuntimeStore;

use super::types::NetworkRescanServerPlan;
use super::types::NetworkRescanTask;
use super::types::compare_local_disk_id;

pub(crate) fn collect_network_rescan_plans(
    runtime_store: &DiskRuntimeStore,
) -> Vec<NetworkRescanServerPlan> {
    let tasks = collect_network_rescan_tasks(runtime_store);
    group_rescan_tasks_by_server(tasks)
        .into_iter()
        .map(|(server_addr, tasks)| NetworkRescanServerPlan { server_addr, tasks })
        .collect()
}

fn collect_network_rescan_tasks(runtime_store: &DiskRuntimeStore) -> Vec<NetworkRescanTask> {
    let mut tasks = runtime_store
        .runtimes()
        .filter_map(|runtime| {
            if !runtime.is_network() {
                return None;
            }

            Some(NetworkRescanTask {
                local_disk_id: runtime.local_disk_id().to_string(),
                server_addr: runtime.server_addr()?.to_string(),
                require_tls: runtime_store
                    .network_server_tls_policy_status(runtime.server_addr()?)
                    .decided_require_tls(),
                remote_disk_id: runtime.remote_disk_id()?.to_string(),
                auth_material: runtime.auth_material()?.to_string(),
                compression_enabled: runtime.network_compression_enabled()?,
                was_mounted: runtime.mounted_target_id().is_some(),
            })
        })
        .collect::<Vec<_>>();
    tasks.sort_by(|left, right| compare_local_disk_id(&left.local_disk_id, &right.local_disk_id));
    tasks
}

fn group_rescan_tasks_by_server(
    tasks: Vec<NetworkRescanTask>,
) -> BTreeMap<String, Vec<NetworkRescanTask>> {
    let mut tasks_by_server = BTreeMap::<String, Vec<NetworkRescanTask>>::new();
    for task in tasks {
        tasks_by_server
            .entry(task.server_addr.clone())
            .or_default()
            .push(task);
    }
    tasks_by_server
}
