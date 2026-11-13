//! Runtime configuration updates for a mounted disk.

use crate::api_error::ApiError;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;

use super::*;

pub fn update_disk(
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

    let read_split_bytes = request
        .read_split_bytes
        .unwrap_or(runtime.read_split_bytes());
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

    let mounted = matches!(runtime.status(), DiskRuntimeStatus::Mounted { .. });
    let compression_changed = request
        .compression_enabled
        .is_some_and(|value| Some(value) != runtime.network_compression_enabled());
    let previous_snapshot = runtime.snapshot();
    runtime.set_user_config(
        disk_name.to_string(),
        request.auto_mount,
        request.configured_read_only,
        read_split_bytes,
    );
    if let (Some(cache_enabled), Some(compression_enabled)) =
        (next_network_cache_enabled, next_network_compression_enabled)
    {
        runtime.set_network_options(cache_enabled, compression_enabled);
    }
    if mounted && compression_changed {
        let cache_enabled = next_network_cache_enabled.unwrap_or(false);
        let compression_enabled = next_network_compression_enabled.unwrap_or(false);
        let versions = if compression_enabled {
            network_core::client::compact_versions_for_cache(cache_enabled)
        } else {
            vec![network_core::client::VERSION_RAW]
        };
        runtime
            .renegotiate_network_compression(&versions)
            .map_err(|error| {
                ApiError::new(
                    "disk-compression-renegotiate",
                    error.to_string(),
                    Some(request.local_disk_id.clone()),
                )
            })?;
    }

    Ok(UpdatedDiskState { previous_snapshot })
}
