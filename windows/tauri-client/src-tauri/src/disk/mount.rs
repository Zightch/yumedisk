//! Disk mount, eject and sync-stop operations.

use backend_rust::DiskParams;
use img_host::ImgHost;

use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::backend::persistence_service;
use crate::backend::session_slot::SessionSlot;
use crate::network::runtime_flow;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

pub fn mount_disk(state: &ClientState, local_disk_id: &str) -> Result<u32, ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);
    mount_disk_locked(
        &state.backend,
        &state.img_host,
        disk_catalog.runtime_store_mut(),
        &state.network_client,
        local_disk_id,
    )
}

pub(super) fn mount_disk_locked(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &std::sync::Mutex<NetworkClientState>,
    local_disk_id: &str,
) -> Result<u32, ApiError> {
    let is_network = runtime_store
        .find_runtime(local_disk_id)
        .ok_or_else(|| disk_not_found_error(local_disk_id))?
        .is_network();
    if is_network {
        return runtime_flow::mount_network_disk(
            backend,
            runtime_store,
            network_client_mutex,
            local_disk_id,
        );
    }
    mount_local_disk(backend, img_host, runtime_store, local_disk_id)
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

    if let Some(media) = runtime.take_media() {
        media.discard_pending();
        drop(media);
    }

    if runtime.is_network() {
        let capacity_bytes = runtime.capacity_bytes();
        let source_read_only = runtime.source_read_only();
        runtime.set_network_unmounted(capacity_bytes, source_read_only);
    } else {
        runtime.set_unmounted();
    }

    Ok(())
}

fn mount_local_disk(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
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

    if runtime.media.is_none() {
        let file_path = runtime.file_path().ok_or_else(|| {
            ApiError::new(
                "held-media-not-found",
                "宿主未持有当前磁盘介质实例",
                Some(local_disk_id.to_string()),
            )
        })?;
        let media = persistence_service::open_file_media(
            img_host,
            file_path,
            runtime.configured_read_only() || runtime.source_read_only(),
        )
        .map(|opened| opened.media)?;
        runtime.restore_media(media);
    }

    let disk_config = build_disk_config(runtime);
    let mut error_text = String::new();
    let media = runtime.take_media().ok_or_else(|| {
        ApiError::new(
            "held-media-not-found",
            "宿主未持有当前磁盘介质实例",
            Some(local_disk_id.to_string()),
        )
    })?;

    match backend.try_create_managed_disk(disk_config, media, Some(&mut error_text)) {
        Ok(device_id) => {
            runtime.set_mounted(device_id);
            Ok(device_id)
        }
        Err(media) => {
            runtime.restore_media(media);
            Err(ApiError::new(
                "mount-disk-failed",
                "挂载磁盘失败",
                Some(error_text),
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

    release_local_target(backend, img_host, runtime, device_id, local_disk_id)
}

/* 非安全删除：应用“拔出”按钮和删除磁盘都直接按 Discard 收口，staging
   记录和 media pending cache 一起丢弃；安全删除只走系统弹出处（资源管理器
   弹出 / 托盘安全删除硬件）。 */
fn release_local_target(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime: &mut DiskRuntime,
    device_id: u32,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    /* 系统把盘弹出时驱动会完成应用的事件槽，事件线程可能已经先一步释放了这个
       target。目标已经不在了就按拔出成功处理，不再报错。 */
    let media = match backend.cold_eject_managed_disk_with_media(device_id, None) {
        Ok(media) => media,
        Err(error) => {
            return Err(ApiError::new(
                "eject-disk-failed",
                "拔出磁盘失败",
                Some(error),
            ));
        }
    };

    if runtime.is_memory() {
        if let Some(media) = media {
            runtime.restore_media(media);
        }
        runtime.set_unmounted();
        return Ok(());
    }

    drop(media);
    runtime.media = None;

    let file_path = runtime.file_path().ok_or_else(|| {
        ApiError::new(
            "disk-not-found",
            "磁盘不存在",
            Some(local_disk_id.to_string()),
        )
    })?;
    match persistence_service::probe_file_media(img_host, file_path) {
        Ok(probe) => {
            runtime.set_file_unmounted(probe.capacity_bytes, probe.read_only);
        }
        Err(_) => runtime.set_file_unmounted(0, false),
    }

    Ok(())
}

pub(super) fn prepare_deleted_local_runtime(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime: &mut DiskRuntime,
) -> Result<(), ApiError> {
    if let Some(device_id) = runtime.mounted_device_id() {
        let media = match backend.cold_eject_managed_disk_with_media(device_id, None) {
            Ok(media) => media,
            Err(error) => {
                return Err(ApiError::new(
                    "delete-disk-failed",
                    "删除磁盘失败",
                    Some(error),
                ));
            }
        };

        if runtime.is_memory() {
            if let Some(media) = media {
                runtime.restore_media(media);
            }
            runtime.set_unmounted();
            return Ok(());
        }

        drop(media);
        runtime.media = None;

        let file_path = runtime.file_path().ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(runtime.local_disk_id().to_string()),
            )
        })?;
        match persistence_service::probe_file_media(img_host, file_path) {
            Ok(probe) => {
                runtime.set_file_unmounted(probe.capacity_bytes, probe.read_only);
            }
            Err(_) => runtime.set_file_unmounted(0, false),
        }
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
