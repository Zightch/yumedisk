mod create;
mod deletion;
mod dto;
mod mapper;
mod query;
mod runtime;
mod update;

use tauri::{AppHandle, State};

use crate::api_error::ApiError;
use crate::state::client_state::ClientState;

pub use dto::*;

#[tauri::command]
pub fn query_managed_disks(state: State<'_, ClientState>) -> QueryManagedDisksResponse {
    query::query_managed_disks(&state)
}

#[tauri::command]
pub fn query_home_disk_list(state: State<'_, ClientState>) -> QueryHomeDiskListResponse {
    query::query_home_disk_list(&state)
}

#[tauri::command]
pub fn rescan_runtime_disks(app: AppHandle) -> Result<RuntimeRescanStartResponse, ApiError> {
    runtime::rescan_runtime_disks(app)
}

#[tauri::command]
pub fn query_runtime_rescan_state(state: State<'_, ClientState>) -> RuntimeRescanStateResponse {
    query::query_runtime_rescan_state(&state)
}

#[tauri::command]
pub fn create_memory_disk(
    state: State<'_, ClientState>,
    request: CreateMemoryDiskRequestDto,
) -> Result<CreateMemoryDiskResponse, ApiError> {
    create::create_memory_disk(&state, request)
}

#[tauri::command]
pub fn pick_raw_file_path() -> PickRawFilePathResponse {
    create::pick_raw_file_path()
}

#[tauri::command]
pub fn pick_new_raw_file_path() -> PickRawFilePathResponse {
    create::pick_new_raw_file_path()
}

#[tauri::command]
pub fn create_file_disk(
    state: State<'_, ClientState>,
    request: CreateFileDiskRequestDto,
) -> Result<CreateFileDiskResponse, ApiError> {
    create::create_file_disk(&state, request)
}

#[tauri::command]
pub fn create_new_file_disk(
    state: State<'_, ClientState>,
    request: CreateNewFileDiskRequestDto,
) -> Result<CreateFileDiskResponse, ApiError> {
    create::create_new_file_disk(&state, request)
}

#[tauri::command]
pub fn mount_disk(
    state: State<'_, ClientState>,
    request: MountDiskRequestDto,
) -> Result<MountDiskResponse, ApiError> {
    runtime::mount_disk(&state, request)
}

#[tauri::command]
pub fn eject_disk(
    state: State<'_, ClientState>,
    request: EjectDiskRequestDto,
) -> Result<(), ApiError> {
    runtime::eject_disk(&state, request)
}

#[tauri::command]
pub fn delete_disk(
    state: State<'_, ClientState>,
    request: DeleteDiskRequestDto,
) -> Result<DeleteDiskResponse, ApiError> {
    deletion::delete_disk(&state, request)
}

#[tauri::command]
pub fn undo_delete_disk(
    state: State<'_, ClientState>,
    request: UndoDeleteDiskRequestDto,
) -> Result<(), ApiError> {
    deletion::undo_delete_disk(&state, request)
}

#[tauri::command]
pub fn commit_deleted_disk(
    state: State<'_, ClientState>,
    request: CommitDeletedDiskRequestDto,
) -> Result<(), ApiError> {
    deletion::commit_deleted_disk(&state, request)
}

#[tauri::command]
pub fn update_disk(
    state: State<'_, ClientState>,
    request: UpdateDiskRequestDto,
) -> Result<(), ApiError> {
    update::update_disk(&state, request)
}
