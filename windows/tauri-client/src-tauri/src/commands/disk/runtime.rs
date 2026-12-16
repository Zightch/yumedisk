use crate::api_error::ApiError;
use crate::state::client_state::ClientState;
use crate::workflow::runtime_disk;

use super::dto::EjectDiskRequestDto;
use super::dto::MountDiskRequestDto;
use super::dto::StopDiskSyncRequestDto;
use super::dto::MountDiskResponse;
pub(super) fn mount_disk(
    state: &ClientState,
    request: MountDiskRequestDto,
) -> Result<MountDiskResponse, ApiError> {
    let device_id = {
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

    Ok(MountDiskResponse { device_id })
}

pub(super) fn stop_disk_sync(
    state: &ClientState,
    request: StopDiskSyncRequestDto,
) -> Result<(), ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    runtime_disk::stop_disk_sync(disk_catalog.runtime_store_mut(), &request.local_disk_id)
}

pub(super) fn eject_disk(
    state: &ClientState,
    request: EjectDiskRequestDto,
) -> Result<(), ApiError> {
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
