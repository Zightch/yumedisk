//! Mount, eject and pre-delete runtime preparation.

use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::backend::persistence_service;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::RemovedDiskRuntime;
use backend_rust::BackendContext;
use backend_rust::DiskConfig;
use backend_rust::Media;

pub fn mount_local_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
) -> Result<u32, ApiError> {
    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(local_disk_id.to_string()),
            )
        })?;

    if let Some(target_id) = runtime.mounted_target_id() {
        return Err(ApiError::new(
            "disk-already-mounted",
            "磁盘已经处于挂载状态",
            Some(target_id.to_string()),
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
        let media = persistence_service::open_raw_file_media(
            file_path,
            runtime.configured_read_only() || runtime.source_read_only(),
        )
        .map(|media| Box::new(media) as Box<dyn Media>)?;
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
        Ok(target_id) => {
            runtime.set_mounted(target_id);
            Ok(target_id)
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

pub fn eject_local_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    let runtime = runtime_store
        .find_runtime_mut(local_disk_id)
        .ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(local_disk_id.to_string()),
            )
        })?;

    let Some(target_id) = runtime.mounted_target_id() else {
        return Err(ApiError::new(
            "disk-not-mounted",
            "磁盘当前未挂载，不能拔出",
            Some(local_disk_id.to_string()),
        ));
    };

    release_local_target(backend, runtime, target_id, local_disk_id)
}

/* 非安全删除：应用“拔出”按钮和删除磁盘都直接按 Discard 收口，staging
   记录和 media pending cache 一起丢弃；安全删除只走系统弹出处（资源管理器
   弹出 / 托盘安全删除硬件）。 */
fn release_local_target(
    backend: &BackendContext,
    runtime: &mut DiskRuntime,
    target_id: u32,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    /* 系统把盘弹出时驱动会完成应用的事件槽，事件线程可能已经先一步释放了这个
       target。目标已经不在了就按拔出成功处理，不再报错。 */
    let mut error_text = String::new();
    let media = match backend.cold_eject_managed_disk_with_media(target_id, Some(&mut error_text)) {
        Ok(media) => media,
        Err(error) => {
            if error_text.is_empty() {
                error_text = error.as_code();
            }
            return Err(ApiError::new(
                "eject-disk-failed",
                "拔出磁盘失败",
                Some(error_text),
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
    match persistence_service::probe_raw_file_media(file_path) {
        Ok(probe) => {
            runtime.set_file_unmounted(probe.capacity_bytes, probe.read_only);
        }
        Err(_) => runtime.set_file_unmounted(0, false),
    }

    Ok(())
}

pub fn prepare_deleted_local_runtime(
    backend: &BackendContext,
    removed_runtime: &mut RemovedDiskRuntime,
) -> Result<(), ApiError> {
    if let Some(target_id) = removed_runtime.runtime.mounted_target_id() {
        let mut error_text = String::new();
        let media = match backend.cold_eject_managed_disk_with_media(target_id, Some(&mut error_text))
        {
            Ok(media) => media,
            Err(error) => {
                if error_text.is_empty() {
                    error_text = error.as_code();
                }
                return Err(ApiError::new(
                    "delete-disk-failed",
                    "删除磁盘失败",
                    Some(error_text),
                ));
            }
        };

        if removed_runtime.runtime.is_memory() {
            if let Some(media) = media {
                removed_runtime.runtime.restore_media(media);
            }
            removed_runtime.runtime.set_unmounted();
            return Ok(());
        }

        drop(media);
        removed_runtime.runtime.media = None;

        let file_path = removed_runtime.runtime.file_path().ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(removed_runtime.runtime.local_disk_id().to_string()),
            )
        })?;
        match persistence_service::probe_raw_file_media(file_path) {
            Ok(probe) => {
                removed_runtime
                    .runtime
                    .set_file_unmounted(probe.capacity_bytes, probe.read_only);
            }
            Err(_) => removed_runtime.runtime.set_file_unmounted(0, false),
        }
    }

    Ok(())
}

fn build_disk_config(runtime: &DiskRuntime) -> DiskConfig {
    DiskConfig {
        sector_size: config_service::query_disk_sector_size_bytes(),
        disk_size_bytes: runtime.capacity_bytes(),
        read_only: runtime.configured_read_only() || runtime.source_read_only(),
        read_split_bytes: runtime.read_split_bytes(),
        friendly_name: runtime.disk_name().to_string(),
        ..DiskConfig::default()
    }
}
