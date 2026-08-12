use tauri::AppHandle;

use crate::api_error::ApiError;
use crate::state::client_state::ClientState;
use crate::workflow::runtime_disk;
use crate::workflow::runtime_rescan;

use super::dto::EjectDiskRequestDto;
use super::dto::MountDiskRequestDto;
use super::dto::MountDiskResponse;
use super::dto::RuntimeRescanStartResponse;

pub(super) fn rescan_runtime_disks(app: AppHandle) -> Result<RuntimeRescanStartResponse, ApiError> {
    runtime_rescan::start_runtime_rescan(app).map(|result| RuntimeRescanStartResponse {
        run_id: result.run_id,
        started: result.started,
        running: result.running,
    })
}

pub(super) fn mount_disk(
    state: &ClientState,
    request: MountDiskRequestDto,
) -> Result<MountDiskResponse, ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let target_id = {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        runtime_disk::mount_disk(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
            &request.local_disk_id,
        )?
    };

    Ok(MountDiskResponse { target_id })
}

pub(super) fn eject_disk(
    state: &ClientState,
    request: EjectDiskRequestDto,
) -> Result<(), ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    runtime_disk::eject_disk(
        &state.backend,
        disk_catalog.runtime_store_mut(),
        &state.network_client,
        &request.local_disk_id,
        request.allow_cache_busy,
    )
}
