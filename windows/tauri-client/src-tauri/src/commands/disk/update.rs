use network_core::config::NetworkRuntimeConfig;

use crate::api_error::ApiError;
use crate::backend::disk_service;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeSnapshot;
use crate::state::network_client::NetworkDiskKey;

use super::dto::UpdateDiskRequestDto;

pub(super) fn update_disk(
    state: &ClientState,
    request: UpdateDiskRequestDto,
) -> Result<(), ApiError> {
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
            read_split_bytes: request.read_split_bytes,
            cache_enabled: request.cache_enabled,
            compression_enabled: request.compression_enabled,
        },
    )?;

    let previous_compression = match &updated_state.previous_snapshot.media {
        DiskMediaConfig::Network {
            compression_enabled,
            ..
        } => *compression_enabled,
        _ => false,
    };
    let live_session_update = disk_catalog
        .runtime_store()
        .find_runtime(&updated_state.previous_snapshot.local_disk_id)
        .and_then(|runtime| {
            let compression_enabled = runtime.network_compression_enabled()?;
            Some((
                runtime.network_key()?,
                compression_enabled,
                runtime.network_cache_enabled().unwrap_or(false),
                previous_compression != compression_enabled,
            ))
        });

    if let Err(error) =
        persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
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
        restore_runtime_from_snapshot(runtime, &updated_state.previous_snapshot);
        return Err(error);
    }

    drop(disk_catalog);
    if let Some(((server_url, remote_disk_id), compression_enabled, cache_enabled, changed)) =
        live_session_update
    {
        let network_client = state
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned");
        if let Some(opened_session) =
            network_client.opened_session(&NetworkDiskKey::new(server_url, remote_disk_id))
        {
            opened_session
                .session
                .set_runtime_config(NetworkRuntimeConfig {
                    compression_enabled,
                });
            if changed {
                let versions = if compression_enabled {
                    network_core::client::compact_versions_for_cache(cache_enabled)
                } else {
                    vec![network_core::client::VERSION_RAW]
                };
                opened_session
                    .session
                    .renegotiate_compact(&versions)
                    .map_err(|error| {
                        ApiError::new(
                            "disk-compression-renegotiate",
                            error.to_string(),
                            Some(updated_state.previous_snapshot.local_disk_id.clone()),
                        )
                    })?;
            }
        }
    }

    Ok(())
}

fn restore_runtime_from_snapshot(runtime: &mut DiskRuntime, snapshot: &DiskRuntimeSnapshot) {
    runtime.set_user_config(
        snapshot.disk_name.clone(),
        snapshot.auto_mount,
        snapshot.configured_read_only,
        snapshot.read_split_bytes,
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
