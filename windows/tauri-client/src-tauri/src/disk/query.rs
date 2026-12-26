//! Disk directory queries.

use std::collections::HashMap;
use std::path::Path;
use std::sync::Mutex;

use backend_rust::DiskSnapshot;
use img_host::ImgHost;

use crate::backend::session_slot::SessionSlot;

use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntimeSnapshot;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

use super::activity::cache_dirty;
use super::activity::has_unflushed_writes;
use super::dto::HomeDiskListItemSnapshot;
use super::dto::HomeDiskListSnapshot;

pub fn query_home_disk_list(state: &ClientState) -> HomeDiskListSnapshot {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    let outcome = super::reconcile::reconcile_locked(state, &mut disk_catalog);
    if outcome.changed {
        let _ = persistence_service::save_client_state(
            &state.backend,
            disk_catalog.runtime_store_mut(),
        );
    }
    build_home_disk_list_snapshot(
        &state.backend,
        disk_catalog.runtime_store(),
        &state.network_client,
        &state.img_host,
    )
}

fn build_home_disk_list_snapshot(
    backend: &SessionSlot,
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    img_host: &ImgHost,
) -> HomeDiskListSnapshot {
    let mut snapshot = map_home_disk_list_snapshot(backend, runtime_store, img_host);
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

fn map_home_disk_list_snapshot(
    backend: &SessionSlot,
    runtime_store: &DiskRuntimeStore,
    img_host: &ImgHost,
) -> HomeDiskListSnapshot {
    let runtime_by_target = backend
        .snapshot_disks()
        .into_iter()
        .map(|snapshot| (snapshot.device_id, snapshot))
        .collect::<HashMap<_, _>>();

    let disks = runtime_store
        .snapshots()
        .into_iter()
        .map(|runtime| map_home_disk_list_item_snapshot(runtime, &runtime_by_target, img_host))
        .collect();
    HomeDiskListSnapshot {
        disks,
        max_disk_count: backend.query_max_disk_count(),
    }
}

pub(super) fn map_home_disk_list_item_snapshot(
    runtime: DiskRuntimeSnapshot,
    runtime_by_target: &HashMap<u32, DiskSnapshot>,
    img_host: &ImgHost,
) -> HomeDiskListItemSnapshot {
    let device_id = match runtime.status {
        DiskRuntimeStatus::Mounted { device_id } => Some(device_id),
        DiskRuntimeStatus::Unmounted
        | DiskRuntimeStatus::Syncing
        | DiskRuntimeStatus::Invalid { .. } => None,
    };
    let runtime_snapshot = device_id.and_then(|value| runtime_by_target.get(&value));
    let file_format = match &runtime.media {
        DiskMediaConfig::File { file_path, .. } => {
            img_host.format_for_path(Path::new(file_path)).ok()
        }
        DiskMediaConfig::Memory { .. } | DiskMediaConfig::Network { .. } => None,
    };

    HomeDiskListItemSnapshot {
        local_disk_id: runtime.local_disk_id,
        disk_name: runtime.disk_name,
        auto_mount: runtime.auto_mount,
        configured_read_only: runtime.configured_read_only,
        source_read_only: runtime.source_read_only,
        cache_busy: runtime_snapshot.map(cache_dirty).unwrap_or(false),
        unflushed_writes: runtime_snapshot.map(has_unflushed_writes).unwrap_or(false),
        invalid_reason: match &runtime.status {
            DiskRuntimeStatus::Invalid { reason } => Some(reason.clone()),
            DiskRuntimeStatus::Unmounted
            | DiskRuntimeStatus::Mounted { .. }
            | DiskRuntimeStatus::Syncing => None,
        },
        status: runtime.status,
        reconnecting: false,
        media: runtime.media,
        file_format,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn home_disk_list_snapshot_reads_max_disk_count_from_backend() {
        let backend = SessionSlot::new();
        let snapshot =
            map_home_disk_list_snapshot(&backend, &DiskRuntimeStore::default(), &ImgHost::empty());

        assert_eq!(snapshot.max_disk_count, backend.query_max_disk_count());
    }
}
