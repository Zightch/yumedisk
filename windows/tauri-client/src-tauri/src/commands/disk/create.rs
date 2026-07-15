use crate::api_error::ApiError;
use crate::backend::disk_service;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::workflow::runtime_rescan;

use super::dto::CreateFileDiskRequestDto;
use super::dto::CreateFileDiskResponse;
use super::dto::CreateMemoryDiskRequestDto;
use super::dto::CreateMemoryDiskResponse;
use super::dto::CreateNewFileDiskRequestDto;
use super::dto::PickRawFilePathResponse;
use super::mapper::map_create_file_format;
use super::mapper::map_requested_memory_media_kind;

pub(super) fn create_memory_disk(
    state: &ClientState,
    request: CreateMemoryDiskRequestDto,
) -> Result<CreateMemoryDiskResponse, ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let local_disk_id = {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");

        let local_disk_id = disk_service::create_memory_disk(
            disk_catalog.runtime_store_mut(),
            disk_service::CreateMemoryDiskRequest {
                disk_name: request.disk_name,
                capacity_mib: request.capacity_mib,
                requested_memory_kind: map_requested_memory_media_kind(
                    request.requested_memory_kind,
                ),
                auto_mount: request.auto_mount,
                read_split_bytes: request.read_split_bytes,
            },
        )?;
        if let Err(error) =
            persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
        {
            let _ = disk_catalog.remove_runtime(&local_disk_id);
            return Err(error);
        }
        local_disk_id
    };

    Ok(CreateMemoryDiskResponse { local_disk_id })
}

pub(super) fn pick_raw_file_path() -> PickRawFilePathResponse {
    PickRawFilePathResponse {
        file_path: disk_service::pick_raw_file_path(),
    }
}

pub(super) fn pick_new_raw_file_path() -> PickRawFilePathResponse {
    PickRawFilePathResponse {
        file_path: disk_service::pick_new_raw_file_path(),
    }
}

pub(super) fn create_file_disk(
    state: &ClientState,
    request: CreateFileDiskRequestDto,
) -> Result<CreateFileDiskResponse, ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let local_disk_id = {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");

        let local_disk_id = disk_service::create_file_disk(
            disk_catalog.runtime_store_mut(),
            disk_service::CreateFileDiskRequest {
                disk_name: request.disk_name,
                file_path: request.file_path,
                auto_mount: request.auto_mount,
                configured_read_only: request.configured_read_only,
                read_split_bytes: request.read_split_bytes,
            },
        )?;
        if let Err(error) =
            persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
        {
            let _ = disk_catalog.remove_runtime(&local_disk_id);
            return Err(error);
        }
        local_disk_id
    };

    Ok(CreateFileDiskResponse { local_disk_id })
}

pub(super) fn create_new_file_disk(
    state: &ClientState,
    request: CreateNewFileDiskRequestDto,
) -> Result<CreateFileDiskResponse, ApiError> {
    runtime_rescan::ensure_runtime_rescan_idle(state)?;

    let local_disk_id = {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");

        let local_disk_id = disk_service::create_new_file_disk(
            disk_catalog.runtime_store_mut(),
            disk_service::CreateNewFileDiskRequest {
                disk_name: request.disk_name,
                file_path: request.file_path,
                capacity_mib: request.capacity_mib,
                file_format: map_create_file_format(request.file_format),
                auto_mount: request.auto_mount,
                read_split_bytes: request.read_split_bytes,
            },
        )?;
        if let Err(error) =
            persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
        {
            let _ = disk_catalog.remove_runtime(&local_disk_id);
            return Err(error);
        }
        local_disk_id
    };

    Ok(CreateFileDiskResponse { local_disk_id })
}
