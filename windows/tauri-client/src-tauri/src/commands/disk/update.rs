use crate::api_error::ApiError;
use crate::backend::disk_service;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::workflow::runtime_rescan;

use super::dto::UpdateDiskRequestDto;

pub(super) fn update_disk(
    state: &ClientState,
    request: UpdateDiskRequestDto,
) -> Result<(), ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");

    let updated_state = disk_service::update_disk(
        disk_catalog.runtime_store_mut(),
        disk_service::UpdateDiskRequest {
            local_disk_id: request.local_disk_id,
            disk_name: request.disk_name,
            auto_mount: request.auto_mount,
            configured_read_only: request.configured_read_only,
        },
    )?;

    if let Err(error) =
        persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store())
    {
        let runtime = disk_catalog
            .runtime_store_mut()
            .find_runtime_mut(&updated_state.previous_snapshot.local_disk_id)
            .ok_or_else(|| {
                ApiError::new(
                    "disk-not-found",
                    "磁盘不存在",
                    Some(updated_state.previous_snapshot.local_disk_id.clone()),
                )
            })?;
        runtime.set_user_config(
            updated_state.previous_snapshot.disk_name,
            updated_state.previous_snapshot.auto_mount,
            updated_state.previous_snapshot.configured_read_only,
        );
        return Err(error);
    }

    Ok(())
}
