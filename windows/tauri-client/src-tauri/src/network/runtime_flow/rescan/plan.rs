use std::collections::BTreeMap;
use std::sync::Mutex;

use crate::network::lock_network_client;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

use super::types::NetworkRescanServerPlan;
use super::types::NetworkRescanTask;
use super::types::compare_local_disk_id;

pub(crate) fn collect_network_rescan_plans(
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> Vec<NetworkRescanServerPlan> {
    let tasks_by_server = group_rescan_tasks_by_server(collect_network_rescan_tasks(runtime_store));
    let mut network_client = lock_network_client(network_client_mutex);
    tasks_by_server
        .into_iter()
        .filter_map(|(server_url, tasks)| {
            let keys = tasks.iter().map(NetworkRescanTask::key).collect::<Vec<_>>();
            network_client
                .reserve_rescan_endpoint(&server_url, &keys)
                .then_some(NetworkRescanServerPlan { tasks })
        })
        .collect()
}

pub(crate) fn finish_network_rescan_plan_reservations(
    network_client_mutex: &Mutex<NetworkClientState>,
    plans: &[NetworkRescanServerPlan],
) {
    let mut network_client = lock_network_client(network_client_mutex);
    for plan in plans {
        for task in &plan.tasks {
            network_client.finish_rescan_key(&task.key());
        }
    }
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
                server_url: runtime.server_url()?.to_string(),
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
            .entry(task.server_url.clone())
            .or_default()
            .push(task);
    }
    tasks_by_server
}
