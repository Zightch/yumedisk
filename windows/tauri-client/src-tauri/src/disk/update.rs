//! Runtime configuration updates for a disk, including live network compact renegotiation.

use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeSnapshot;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkDiskKey;

use super::dto::UpdateDiskRequest;
use super::dto::UpdatedDiskState;

pub fn update_disk(state: &ClientState, request: UpdateDiskRequest) -> Result<(), ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);

    let profile = disk_catalog
        .runtime_store()
        .find_runtime(&request.local_disk_id)
        .and_then(DiskRuntime::profile_update);
    let _update = profile
        .as_ref()
        .map(|lock| super::mount::try_profile_update(lock, &request.local_disk_id))
        .transpose()?;
    let updated_state = update_disk_in_store(disk_catalog.runtime_store_mut(), request)?;
    let local_disk_id = updated_state.previous_snapshot.local_disk_id.clone();

    let live_session_update = disk_catalog
        .runtime_store()
        .find_runtime(&local_disk_id)
        .and_then(|runtime| {
            let compression_enabled = runtime.network_compression_enabled()?;
            let cache_enabled = runtime.network_cache_enabled().unwrap_or(false);
            let (server, disk) = runtime.network_key()?;
            let session = state
                .network_client
                .lock()
                .expect("network client")
                .opened_session(&NetworkDiskKey::new(server, disk))?;
            Some((session, compression_enabled, cache_enabled))
        });

    if let Err(error) =
        persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
    {
        let runtime = disk_catalog
            .runtime_store_mut()
            .find_runtime_mut(&local_disk_id)
            .ok_or_else(|| {
                ApiError::new("disk-not-found", "磁盘不存在", Some(local_disk_id.clone()))
            })?;
        restore_runtime_from_snapshot(runtime, &updated_state.previous_snapshot);
        return Err(error);
    }

    drop(disk_catalog);
    if let Some((opened_session, compression_enabled, cache_enabled)) = live_session_update {
        host_runtime::network::renegotiate_compact_profile(
            &opened_session.session,
            &opened_session.compact,
            cache_enabled,
            compression_enabled,
        )
        .map_err(|error| {
            ApiError::new(
                "disk-compression-renegotiate",
                error.to_string(),
                Some(local_disk_id.clone()),
            )
        })?;
    }

    Ok(())
}

pub(super) fn update_disk_in_store(
    runtime_store: &mut DiskRuntimeStore,
    request: UpdateDiskRequest,
) -> Result<UpdatedDiskState, ApiError> {
    let disk_name = request.disk_name.trim();
    if disk_name.is_empty() {
        return Err(ApiError::new("invalid-disk-name", "磁盘名称不能为空", None));
    }

    let runtime = runtime_store
        .find_runtime_mut(&request.local_disk_id)
        .ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(request.local_disk_id.to_string()),
            )
        })?;

    if runtime.source_read_only() && request.configured_read_only != runtime.configured_read_only()
    {
        return Err(ApiError::new(
            "disk-read-only-locked",
            "源介质当前为只读，不能修改只读选项",
            Some(request.local_disk_id),
        ));
    }

    let current_network_cache_enabled = runtime.network_cache_enabled();
    let requested_network_cache_enabled =
        current_network_cache_enabled.map(|current| request.cache_enabled.unwrap_or(current));
    let next_network_cache_enabled = requested_network_cache_enabled.map(|cache_enabled| {
        if request.configured_read_only || runtime.source_read_only() {
            return false;
        }
        cache_enabled
    });
    let next_network_compression_enabled = runtime
        .network_compression_enabled()
        .map(|current| request.compression_enabled.unwrap_or(current));

    if runtime.source_read_only() && request.cache_enabled.is_some_and(|value| value) {
        return Err(ApiError::new(
            "disk-network-cache-locked",
            "源介质当前为只读，缓存选项固定关闭",
            Some(request.local_disk_id.clone()),
        ));
    }

    if runtime.is_syncing()
        && (next_network_cache_enabled != runtime.network_cache_enabled()
            || request.configured_read_only != runtime.configured_read_only())
    {
        return Err(ApiError::new(
            "disk-syncing",
            "磁盘正在同步，暂不能修改缓存选项",
            Some(request.local_disk_id.clone()),
        ));
    }

    if matches!(runtime.status(), DiskRuntimeStatus::Mounted { .. })
        && request.configured_read_only == runtime.configured_read_only()
        && next_network_cache_enabled != runtime.network_cache_enabled()
    {
        return Err(ApiError::new(
            "disk-network-cache-mounted",
            "网络盘已挂载，不能修改缓存选项",
            Some(request.local_disk_id.clone()),
        ));
    }

    let previous_snapshot = runtime.snapshot();
    runtime.set_user_config(
        disk_name.to_string(),
        request.auto_mount,
        request.configured_read_only,
    );
    if let (Some(cache_enabled), Some(compression_enabled)) =
        (next_network_cache_enabled, next_network_compression_enabled)
    {
        runtime.set_network_options(cache_enabled, compression_enabled);
    }
    Ok(UpdatedDiskState { previous_snapshot })
}

fn restore_runtime_from_snapshot(runtime: &mut DiskRuntime, snapshot: &DiskRuntimeSnapshot) {
    runtime.set_user_config(
        snapshot.disk_name.clone(),
        snapshot.auto_mount,
        snapshot.configured_read_only,
    );

    if let DiskMediaConfig::Network {
        cache_enabled,
        compression_enabled,
        ..
    } = &snapshot.media
    {
        runtime.set_network_options(*cache_enabled, *compression_enabled);
    }
}
