mod dto;
mod mapper;

use tauri::State;

use crate::api_error::ApiError;
use crate::disk;
use crate::state::client_state::ClientState;

pub use dto::*;

use mapper::build_home_disk_list_response;
use mapper::map_file_format_info;
use mapper::map_memory_disk_create_policy;
use mapper::map_requested_memory_media_kind;

#[tauri::command]
pub fn query_home_disk_list(state: State<'_, ClientState>) -> QueryHomeDiskListResponse {
    build_home_disk_list_response(disk::query_home_disk_list(&state))
}

#[tauri::command]
pub fn query_file_formats(state: State<'_, ClientState>) -> QueryFileFormatsResponse {
    QueryFileFormatsResponse {
        formats: state
            .img_host
            .formats()
            .into_iter()
            .map(map_file_format_info)
            .collect(),
    }
}

#[tauri::command]
pub fn resolve_memory_disk_create_policy(
    request: ResolveMemoryDiskCreatePolicyRequestDto,
) -> MemoryDiskCreatePolicyDto {
    map_memory_disk_create_policy(disk::resolve_memory_create_policy(
        map_requested_memory_media_kind(request.requested_memory_kind),
        request.capacity_mib,
    ))
}

#[tauri::command]
pub fn create_memory_disk(
    state: State<'_, ClientState>,
    request: CreateMemoryDiskRequestDto,
) -> Result<CreateMemoryDiskResponse, ApiError> {
    let local_disk_id = disk::create_memory_disk(
        &state,
        disk::CreateMemoryDiskRequest {
            disk_name: request.disk_name,
            capacity_mib: request.capacity_mib,
            requested_memory_kind: map_requested_memory_media_kind(
                request.requested_memory_kind,
            ),
            auto_mount: request.auto_mount,
        },
    )?;
    Ok(CreateMemoryDiskResponse { local_disk_id })
}

#[tauri::command]
pub fn pick_raw_file_path() -> PickRawFilePathResponse {
    PickRawFilePathResponse {
        file_path: disk::pick_raw_file_path(),
    }
}

#[tauri::command]
pub fn pick_new_raw_file_path() -> PickRawFilePathResponse {
    PickRawFilePathResponse {
        file_path: disk::pick_new_raw_file_path(),
    }
}

#[tauri::command]
pub fn create_file_disk(
    state: State<'_, ClientState>,
    request: CreateFileDiskRequestDto,
) -> Result<CreateFileDiskResponse, ApiError> {
    let local_disk_id = disk::create_file_disk(
        &state,
        disk::CreateFileDiskRequest {
            disk_name: request.disk_name,
            file_path: request.file_path,
            auto_mount: request.auto_mount,
            configured_read_only: request.configured_read_only,
        },
    )?;
    Ok(CreateFileDiskResponse { local_disk_id })
}

#[tauri::command]
pub fn create_new_file_disk(
    state: State<'_, ClientState>,
    request: CreateNewFileDiskRequestDto,
) -> Result<CreateFileDiskResponse, ApiError> {
    let local_disk_id = disk::create_new_file_disk(
        &state,
        disk::CreateNewFileDiskRequest {
            disk_name: request.disk_name,
            file_path: request.file_path,
            capacity_mib: request.capacity_mib,
            file_format: request.file_format,
            auto_mount: request.auto_mount,
        },
    )?;
    Ok(CreateFileDiskResponse { local_disk_id })
}

#[tauri::command]
pub fn mount_disk(
    state: State<'_, ClientState>,
    request: MountDiskRequestDto,
) -> Result<MountDiskResponse, ApiError> {
    let device_id = disk::mount_disk(&state, &request.local_disk_id, request.repair)?;
    Ok(MountDiskResponse { device_id })
}

#[tauri::command]
pub fn eject_disk(
    state: State<'_, ClientState>,
    request: EjectDiskRequestDto,
) -> Result<(), ApiError> {
    disk::eject_disk(
        &state,
        &request.local_disk_id,
        request.allow_cache_busy,
    )
}

#[tauri::command]
pub fn stop_disk_sync(
    state: State<'_, ClientState>,
    request: StopDiskSyncRequestDto,
) -> Result<(), ApiError> {
    disk::stop_disk_sync(&state, &request.local_disk_id)
}

#[tauri::command]
pub fn delete_disk(
    state: State<'_, ClientState>,
    request: DeleteDiskRequestDto,
) -> Result<DeleteDiskResponse, ApiError> {
    let deletion_id = disk::delete_disk(&state, &request.local_disk_id)?;
    Ok(DeleteDiskResponse { deletion_id })
}

#[tauri::command]
pub fn undo_delete_disk(
    state: State<'_, ClientState>,
    request: UndoDeleteDiskRequestDto,
) -> Result<(), ApiError> {
    disk::undo_delete_disk(&state, &request.deletion_id)
}

#[tauri::command]
pub fn commit_deleted_disk(
    state: State<'_, ClientState>,
    request: CommitDeletedDiskRequestDto,
) -> Result<(), ApiError> {
    disk::commit_deleted_disk(&state, &request.deletion_id)
}

#[tauri::command]
pub fn update_disk(
    state: State<'_, ClientState>,
    request: UpdateDiskRequestDto,
) -> Result<(), ApiError> {
    disk::update_disk(
        &state,
        disk::UpdateDiskRequest {
            local_disk_id: request.local_disk_id,
            disk_name: request.disk_name,
            auto_mount: request.auto_mount,
            configured_read_only: request.configured_read_only,
            cache_enabled: request.cache_enabled,
            compression_enabled: request.compression_enabled,
        },
    )
}
