//! Disk mount, eject and sync-stop operations.

use backend_rust::DiskParams;
use img_host::ImgHost;

use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::network::runtime_flow;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use host_runtime::session::SessionSlot;

pub fn mount_disk(state: &ClientState, local_disk_id: &str, repair: bool) -> Result<u32, ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);
    mount_from_catalog(
        &state.backend,
        &state.img_host,
        &state.disk_catalog,
        disk_catalog,
        &state.network_client,
        local_disk_id,
        repair,
    )
}

pub(super) fn mount_from_catalog(
    backend: &SessionSlot,
    img_host: &ImgHost,
    catalog: &std::sync::Mutex<crate::state::disk_catalog::DiskCatalogState>,
    mut guard: std::sync::MutexGuard<'_, crate::state::disk_catalog::DiskCatalogState>,
    network: &std::sync::Mutex<NetworkClientState>,
    id: &str,
    repair: bool,
) -> Result<u32, ApiError> {
    let store = guard.runtime_store_mut();
    let runtime = store
        .find_runtime(id)
        .ok_or_else(|| disk_not_found_error(id))?;
    let Some(profile) = runtime.profile_update() else {
        return mount_local_disk(backend, img_host, store, id, repair);
    };
    let _update = try_profile_update(&profile, id)?;
    let prepared = runtime_flow::prepare_network_mount(store, network, id)?;
    drop(guard);
    runtime_flow::mount_network_disk(backend, catalog, network, id, prepared, &profile)
}

// 调用方已经持有目录锁。协商完成还需取回该锁，此处不能阻塞等待。
pub(super) fn try_profile_update<'a>(
    profile: &'a std::sync::Mutex<()>,
    id: &str,
) -> Result<std::sync::MutexGuard<'a, ()>, ApiError> {
    profile.try_lock().map_err(|_| {
        ApiError::new(
            "disk-busy",
            "网络盘正在协商，请稍后再试",
            Some(id.to_owned()),
        )
    })
}

pub fn eject_disk(
    state: &ClientState,
    local_disk_id: &str,
    allow_cache_busy: bool,
) -> Result<(), ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);

    let is_network = disk_catalog
        .runtime_store()
        .find_runtime(local_disk_id)
        .ok_or_else(|| disk_not_found_error(local_disk_id))?
        .is_network();
    if is_network {
        return runtime_flow::eject_network_disk(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            local_disk_id,
            &state.network_client,
            allow_cache_busy,
        );
    }
    eject_local_disk(
        &state.backend,
        &state.img_host,
        disk_catalog.runtime_store_mut(),
        local_disk_id,
    )
}

pub fn stop_disk_sync(state: &ClientState, local_disk_id: &str) -> Result<(), ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);
    stop_disk_sync_in_store(disk_catalog.runtime_store_mut(), local_disk_id)
}

pub(super) fn stop_disk_sync_in_store(
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| disk_not_found_error(local_disk_id))?;

    if !runtime.is_syncing() {
        return Err(ApiError::new(
            "disk-not-syncing",
            "磁盘当前没有待同步的数据",
            Some(local_disk_id.to_string()),
        ));
    }

    runtime.stop_sync();
    Ok(())
}

fn mount_local_disk(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
    repair: bool,
) -> Result<u32, ApiError> {
    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| disk_not_found_error(local_disk_id))?;

    if let Some(device_id) = runtime.mounted_device_id() {
        return Err(ApiError::new(
            "disk-already-mounted",
            "磁盘已经处于挂载状态",
            Some(device_id.to_string()),
        ));
    }

    if runtime.is_syncing() {
        return Err(ApiError::new(
            "disk-syncing",
            "磁盘正在同步，暂不能挂载",
            Some(local_disk_id.to_string()),
        ));
    }

    if !runtime.is_file() && runtime.invalid_reason().is_some() {
        let reason = runtime.invalid_reason().map(str::to_owned);
        return Err(ApiError::new(
            "disk-invalid",
            "磁盘当前无效，不能挂载",
            reason,
        ));
    }

    if runtime.held_media().is_none() {
        let file_path = runtime.file_path().ok_or_else(|| {
            ApiError::new(
                "held-media-not-found",
                "宿主未持有当前磁盘介质实例",
                Some(local_disk_id.to_string()),
            )
        })?;
        let media = crate::backend::media::open_file_media(
            img_host,
            file_path,
            runtime.configured_read_only() || runtime.source_read_only(),
            repair,
        )
        .map(|opened| opened.media)?;
        runtime.restore_media(media);
    }

    let disk_config = build_disk_config(runtime);
    let media = runtime.held_media().cloned().ok_or_else(|| {
        ApiError::new(
            "held-media-not-found",
            "宿主未持有当前磁盘介质实例",
            Some(local_disk_id.to_string()),
        )
    })?;

    match backend.create_disk(disk_config, media) {
        Ok(device_id) => {
            runtime.set_mounted(device_id);
            Ok(device_id)
        }
        Err(failure) => {
            // The runtime still holds its own Media Arc; drop the error copy.
            let _ = failure.media;
            Err(ApiError::new(
                "mount-disk-failed",
                "挂载磁盘失败",
                Some(failure.code),
            ))
        }
    }
}

pub(super) fn eject_local_disk(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| disk_not_found_error(local_disk_id))?;

    let Some(device_id) = runtime.mounted_device_id() else {
        return Err(ApiError::new(
            "disk-not-mounted",
            "磁盘当前未挂载，不能拔出",
            Some(local_disk_id.to_string()),
        ));
    };

    release_local_target(backend, img_host, runtime, device_id)
        .map_err(|error| ApiError::new("eject-disk-failed", "拔出磁盘失败", Some(error)))
}

fn release_local_target(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime: &mut DiskRuntime,
    device_id: u32,
) -> Result<(), String> {
    if runtime.adoption_pending() {
        return Err("disk-removing".into());
    }
    let _removed = backend.remove_disk(device_id, backend_rust::RemovePolicy::Discard)?;
    if runtime.is_memory() {
        runtime.set_unmounted();
    } else {
        runtime.take_media();
        let probe = runtime
            .file_path()
            .and_then(|path| crate::backend::media::probe_file_media(img_host, path).ok());
        match probe {
            Some(p) => runtime.set_file_unmounted(p.capacity_bytes, p.read_only),
            None => runtime.set_file_unmounted(0, false),
        }
    }
    Ok(())
}

pub(super) fn prepare_deleted_local_runtime(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime: &mut DiskRuntime,
) -> Result<(), ApiError> {
    if let Some(id) = runtime.mounted_device_id() {
        release_local_target(backend, img_host, runtime, id)
            .map_err(|error| ApiError::new("delete-disk-failed", "删除磁盘失败", Some(error)))?;
    }
    Ok(())
}

fn build_disk_config(runtime: &DiskRuntime) -> DiskParams {
    DiskParams {
        sector_size: config_service::query_disk_sector_size_bytes(),
        read_only: runtime.configured_read_only() || runtime.source_read_only(),
        friendly_name: runtime.disk_name().to_string(),
        ..DiskParams::default()
    }
}

fn disk_not_found_error(local_disk_id: &str) -> ApiError {
    ApiError::new(
        "disk-not-found",
        "磁盘不存在",
        Some(local_disk_id.to_string()),
    )
}
