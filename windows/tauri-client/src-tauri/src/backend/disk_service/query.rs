//! Disk inventory queries.

use crate::state::disk_runtime::DiskRuntimeSnapshot;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use backend_rust::BackendContext;
use backend_rust::ManagedDiskSnapshot;
use std::collections::HashMap;

use super::*;

pub fn query_managed_disks(backend: &BackendContext) -> Vec<ManagedDiskSnapshot> {
    backend.snapshot_managed_disks()
}

pub fn query_home_disk_list(
    backend: &BackendContext,
    runtime_store: &DiskRuntimeStore,
) -> HomeDiskListSnapshot {
    let runtime_by_target = backend
        .snapshot_managed_disks()
        .into_iter()
        .map(|snapshot| (snapshot.device_id, snapshot))
        .collect::<HashMap<_, _>>();

    let disks = runtime_store
        .snapshots()
        .into_iter()
        .map(|runtime| map_home_disk_list_item_snapshot(runtime, &runtime_by_target))
        .collect();

    HomeDiskListSnapshot { disks }
}

pub(super) fn map_home_disk_list_item_snapshot(
    runtime: DiskRuntimeSnapshot,
    runtime_by_target: &HashMap<u32, ManagedDiskSnapshot>,
) -> HomeDiskListItemSnapshot {
    let device_id = match runtime.status {
        DiskRuntimeStatus::Mounted { device_id } => Some(device_id),
        DiskRuntimeStatus::Unmounted
        | DiskRuntimeStatus::Syncing
        | DiskRuntimeStatus::Invalid { .. } => None,
    };
    let runtime_snapshot = device_id.and_then(|value| runtime_by_target.get(&value));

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
        online: runtime_snapshot
            .map(|snapshot| snapshot.online)
            .unwrap_or(false),
        reconnecting: false,
        device_id,
        lifecycle_text: runtime_snapshot
            .map(|snapshot| snapshot.lifecycle_text.clone())
            .unwrap_or_default(),
        media: runtime.media,
    }
}
