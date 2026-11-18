use std::sync::Mutex;

use backend_rust::BackendContext;

use crate::api_error::ApiError;
use crate::backend::disk_service;
use crate::network::runtime_flow;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::RemovedDiskRuntime;
use crate::state::network_client::NetworkClientState;

use super::network_runtime;

pub fn query_home_disk_list(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> disk_service::HomeDiskListSnapshot {
    network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);
    reconcile_ejected_targets(backend, runtime_store);
    query_home_disk_list_without_sync(backend, runtime_store, network_client_mutex)
}

/// 系统侧（任务栏“安全删除硬件”）把磁盘移除后，驱动不会收到通知；这里按
/// 磁盘设备是否存在做一次兜底。设备消失要持续一段时间才判定为弹出，
/// 避免刚挂载、设备还没枚举出来时把 mount 撤销掉。
static ABSENT_TRACKER: std::sync::OnceLock<
    std::sync::Mutex<std::collections::HashMap<String, std::time::Instant>>,
> = std::sync::OnceLock::new();

const ABSENT_GRACE: std::time::Duration = std::time::Duration::from_millis(1500);

fn reconcile_ejected_targets(backend: &BackendContext, runtime_store: &mut DiskRuntimeStore) {
    let mounted = runtime_store
        .snapshots()
        .into_iter()
        .filter_map(|runtime| match runtime.status {
            crate::state::disk_runtime::DiskRuntimeStatus::Mounted { target_id } => {
                Some((runtime.local_disk_id, target_id))
            }
            _ => None,
        })
        .collect::<Vec<_>>();

    let tracker = ABSENT_TRACKER.get_or_init(|| std::sync::Mutex::new(std::collections::HashMap::new()));
    let mut absent = tracker.lock().expect("absent tracker poisoned");
    let now = std::time::Instant::now();
    let mounted_ids = mounted
        .iter()
        .map(|(local_disk_id, _)| local_disk_id.clone())
        .collect::<std::collections::HashSet<_>>();
    absent.retain(|local_disk_id, _| mounted_ids.contains(local_disk_id));

    for (local_disk_id, target_id) in mounted {
        if disk_service::is_target_present(target_id) {
            absent.remove(&local_disk_id);
            continue;
        }

        let first_absent = *absent.entry(local_disk_id.clone()).or_insert(now);
        if now.duration_since(first_absent) < ABSENT_GRACE {
            continue;
        }
        absent.remove(&local_disk_id);

        let mut error_text = String::new();
        if let Some(media) = backend.remove_managed_disk_with_media(target_id, Some(&mut error_text)) {
            drop(media);
        }
        if let Some(runtime) = runtime_store.find_runtime_mut(&local_disk_id) {
            runtime.set_unmounted();
        }
    }
}

pub fn query_home_disk_list_without_sync(
    backend: &BackendContext,
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> disk_service::HomeDiskListSnapshot {
    let mut snapshot = disk_service::query_home_disk_list(backend, runtime_store);
    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    for disk in &mut snapshot.disks {
        if let DiskMediaConfig::Network {
            server_url,
            remote_disk_id,
            ..
        } = &disk.media
        {
            disk.reconnecting = network_client.is_reconnecting_for_disk(server_url, remote_disk_id);
        }
    }
    snapshot
}

pub fn mount_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
) -> Result<u32, ApiError> {
    network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);

    if runtime_store
        .find_runtime(local_disk_id)
        .ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(local_disk_id.to_string()),
            )
        })?
        .is_network()
    {
        return runtime_flow::mount_network_disk(
            backend,
            runtime_store,
            network_client_mutex,
            local_disk_id,
        );
    }

    disk_service::mount_local_disk(backend, runtime_store, local_disk_id)
}

pub fn eject_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
    allow_cache_busy: bool,
) -> Result<(), ApiError> {
    network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);

    if runtime_store
        .find_runtime(local_disk_id)
        .ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(local_disk_id.to_string()),
            )
        })?
        .is_network()
    {
        return runtime_flow::eject_network_disk(
            backend,
            runtime_store,
            local_disk_id,
            network_client_mutex,
            allow_cache_busy,
        );
    }

    disk_service::eject_local_disk(backend, runtime_store, local_disk_id)
}

pub fn prepare_deleted_runtime(
    backend: &BackendContext,
    removed_runtime: &mut RemovedDiskRuntime,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> Result<(), ApiError> {
    if removed_runtime.runtime.is_network() {
        runtime_flow::prepare_deleted_network_runtime(
            backend,
            removed_runtime,
            network_client_mutex,
        )
    } else {
        disk_service::prepare_deleted_local_runtime(backend, removed_runtime)
    }
}

pub fn commit_deleted_runtime(
    removed_runtime: &RemovedDiskRuntime,
    network_client_mutex: &Mutex<NetworkClientState>,
) {
    if removed_runtime.runtime.is_network() {
        runtime_flow::commit_deleted_network_session(removed_runtime, network_client_mutex);
    }
}
