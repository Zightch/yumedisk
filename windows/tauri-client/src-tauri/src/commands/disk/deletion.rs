use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::state::disk_catalog::PendingDiskDeletion;
use crate::workflow::network_runtime;
use crate::workflow::runtime_disk;
use crate::workflow::runtime_rescan;

use super::dto::CommitDeletedDiskRequestDto;
use super::dto::DeleteDiskRequestDto;
use super::dto::DeleteDiskResponse;
use super::dto::UndoDeleteDiskRequestDto;

pub(super) fn delete_disk(
    state: &ClientState,
    request: DeleteDiskRequestDto,
) -> Result<DeleteDiskResponse, ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    network_runtime::sync_runtime_state(
        &state.backend,
        disk_catalog.runtime_store_mut(),
        &state.network_client,
    );

    let Some(mut removed_runtime) = disk_catalog.remove_runtime(&request.local_disk_id) else {
        return Err(ApiError::new(
            "disk-not-found",
            "磁盘不存在",
            Some(request.local_disk_id),
        ));
    };

    if let Err(error) = runtime_disk::prepare_deleted_runtime(
        &state.backend,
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
    Ok(DeleteDiskResponse {
        deletion_id,
        undo_available: true,
    })
}

pub(super) fn undo_delete_disk(
    state: &ClientState,
    request: UndoDeleteDiskRequestDto,
) -> Result<(), ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");

    let pending_deletion = disk_catalog
        .take_pending_deletion(&request.deletion_id)
        .ok_or_else(|| {
            ApiError::new(
                "pending-deletion-not-found",
                "删除撤销窗口已结束",
                Some(request.deletion_id.clone()),
            )
        })?;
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

pub(super) fn commit_deleted_disk(
    state: &ClientState,
    request: CommitDeletedDiskRequestDto,
) -> Result<(), ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");

    disk_catalog
        .commit_pending_deletion(&request.deletion_id)
        .ok_or_else(|| {
            ApiError::new(
                "pending-deletion-not-found",
                "删除撤销窗口已结束",
                Some(request.deletion_id),
            )
        })?;

    Ok(())
}
