//! Disk deletion lifecycle: delete, undo and commit.

use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::network::runtime_flow;
use crate::state::client_state::ClientState;
use crate::state::disk_catalog::PendingDiskDeletion;
use crate::state::disk_runtime::RemovedDiskRuntime;
use crate::state::network_client::NetworkClientState;
use host_runtime::session::SessionSlot;

use super::mount::prepare_deleted_local_runtime;

pub fn delete_disk(state: &ClientState, local_disk_id: &str) -> Result<String, ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);

    let Some(mut removed_runtime) = disk_catalog.remove_runtime(local_disk_id) else {
        return Err(ApiError::new(
            "disk-not-found",
            "磁盘不存在",
            Some(local_disk_id.to_string()),
        ));
    };

    if let Err(error) = prepare_deleted_runtime(
        &state.backend,
        &state.img_host,
        &mut removed_runtime,
        &state.network_client,
    ) {
        disk_catalog.restore_removed_runtime(removed_runtime);
        return Err(error);
    }

    if let Err(error) =
        persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
    {
        disk_catalog.restore_removed_runtime(removed_runtime);
        return Err(error);
    }

    let deletion_id = disk_catalog.stage_pending_deletion(removed_runtime);
    Ok(deletion_id)
}

pub fn undo_delete_disk(state: &ClientState, deletion_id: &str) -> Result<(), ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);

    let pending_deletion = disk_catalog
        .take_pending_deletion(deletion_id)
        .ok_or_else(|| pending_deletion_not_found(deletion_id))?;
    let local_disk_id = pending_deletion
        .removed_runtime
        .runtime
        .local_disk_id()
        .to_string();
    let deletion_id = pending_deletion.deletion_id.clone();

    disk_catalog.restore_removed_runtime(pending_deletion.removed_runtime);

    if let Err(error) =
        persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
    {
        let removed_runtime = disk_catalog.remove_runtime(&local_disk_id).ok_or_else(|| {
            ApiError::new("disk-not-found", "磁盘不存在", Some(local_disk_id.clone()))
        })?;
        disk_catalog.restore_pending_deletion(PendingDiskDeletion {
            deletion_id,
            removed_runtime,
        });

        return Err(error);
    }

    Ok(())
}

pub fn commit_deleted_disk(state: &ClientState, deletion_id: &str) -> Result<(), ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);

    let pending_deletion = disk_catalog
        .take_pending_deletion(deletion_id)
        .ok_or_else(|| pending_deletion_not_found(deletion_id))?;

    commit_deleted_runtime(&pending_deletion.removed_runtime, &state.network_client);

    Ok(())
}

fn pending_deletion_not_found(deletion_id: &str) -> ApiError {
    ApiError::new(
        "pending-deletion-not-found",
        "删除撤销窗口已结束",
        Some(deletion_id.to_string()),
    )
}

fn prepare_deleted_runtime(
    backend: &SessionSlot,
    img_host: &img_host::ImgHost,
    removed_runtime: &mut RemovedDiskRuntime,
    network_client_mutex: &std::sync::Mutex<NetworkClientState>,
) -> Result<(), ApiError> {
    if removed_runtime.runtime.is_syncing() || removed_runtime.runtime.adoption_pending() {
        return Err(ApiError::new(
            "disk-syncing",
            "磁盘正在同步，暂不能删除",
            Some(removed_runtime.runtime.local_disk_id().to_string()),
        ));
    }

    if removed_runtime.runtime.is_network() {
        runtime_flow::prepare_deleted_network_runtime(
            backend,
            removed_runtime,
            network_client_mutex,
        )
    } else {
        prepare_deleted_local_runtime(backend, img_host, &mut removed_runtime.runtime)
    }
}

fn commit_deleted_runtime(
    removed_runtime: &RemovedDiskRuntime,
    network_client_mutex: &std::sync::Mutex<NetworkClientState>,
) {
    if removed_runtime.runtime.is_network() {
        runtime_flow::commit_deleted_network_session(removed_runtime, network_client_mutex);
    }
}
