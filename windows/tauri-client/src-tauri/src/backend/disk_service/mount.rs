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
use std::sync::mpsc;
use std::time::Duration;

/* 系统弹出调用（`CM_Request_Device_Eject`）的等待上限。正常情况下系统会同步
   返回；超过这个时间说明 PnP 侧卡住，不再等，按冷拔直接停用 target。 */
const EJECT_SYSTEM_TIMEOUT: Duration = Duration::from_secs(5);

/// 在独立线程里执行 `task`，超过 `timeout` 没有结果就返回 `None`。超时后线程
/// 继续跑完，结果丢弃。
fn run_with_timeout<T, F>(timeout: Duration, task: F) -> Option<T>
where
    T: Send + 'static,
    F: FnOnce() -> T + Send + 'static,
{
    let (sender, receiver) = mpsc::channel();
    std::thread::spawn(move || {
        let _ = sender.send(task());
    });
    receiver.recv_timeout(timeout).ok()
}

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

    /* 先标记为未挂载，避免事件槽把这次拔出当成一次系统弹出再做一遍清理；
       被系统拒绝时恢复挂载状态。 */
    runtime.set_unmounted();
    let outcome = run_with_timeout(EJECT_SYSTEM_TIMEOUT, move || {
        super::eject::eject_target(target_id)
    });
    if outcome.is_none() {
        /* 系统在超时内没有回应：不再等正常路径，按冷拔停用 target。数据可能
           还没来得及交给应用，由调用方的提示文案承担。 */
        return force_eject_local_disk(backend, runtime, target_id, local_disk_id);
    }
    match outcome.expect("timeout handled above") {
        super::eject::EjectOutcome::Rejected { veto, veto_name } => {
            runtime.set_mounted(target_id);
            return Err(ApiError::new(
                "disk-in-use",
                "磁盘正在使用中，无法安全拔出",
                Some(format!(
                    "{} ({})",
                    super::eject::veto_reason_text(veto),
                    veto_name
                )),
            ));
        }
        /* 系统弹出被接受，或者设备已经不在系统里（同一时刻完成的系统弹出）：
           剩下的 target 由应用自己释放。 */
        super::eject::EjectOutcome::Removed | super::eject::EjectOutcome::NotFound => {}
        /* 系统调用本身失败（不是 veto）：不能当成“可以拔出”，保留挂载状态
           并把错误交给用户，避免绕过系统的占用检查强拆。 */
        super::eject::EjectOutcome::Error(code) => {
            runtime.set_mounted(target_id);
            return Err(ApiError::new(
                "eject-disk-failed",
                "系统拒绝执行弹出",
                Some(format!("CONFIGRET 0x{:08X}", code)),
            ));
        }
    }

    release_local_target(backend, runtime, target_id, local_disk_id)
}

/* 系统侧已经放行（或设备已不在系统里）之后，把 AppKernel 里的 target 和介质
   收回、runtime 转回未挂载。超时兜底也走这里，语义是冷拔。 */
fn release_local_target(
    backend: &BackendContext,
    runtime: &mut DiskRuntime,
    target_id: u32,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    /* 系统把盘弹出时驱动会完成应用的事件槽，事件线程可能已经先一步释放了这个
       target。目标已经不在了就按拔出成功处理，不再报错。 */
    let mut error_text = String::new();
    let media = match backend.remove_managed_disk_with_media(target_id, Some(&mut error_text)) {
        Some(media) => Some(media),
        None => {
            let still_registered = backend
                .snapshot_managed_disks()
                .iter()
                .any(|snapshot| snapshot.target_id == target_id);
            if still_registered {
                return Err(ApiError::new(
                    "eject-disk-failed",
                    "拔出磁盘失败",
                    Some(error_text),
                ));
            }
            None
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

/* 系统弹出在超时内没有回应：不再走正常路径，直接停用 target。 */
fn force_eject_local_disk(
    backend: &BackendContext,
    runtime: &mut DiskRuntime,
    target_id: u32,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    release_local_target(backend, runtime, target_id, local_disk_id)
}

pub fn prepare_deleted_local_runtime(
    backend: &BackendContext,
    removed_runtime: &mut RemovedDiskRuntime,
) -> Result<(), ApiError> {
    if let Some(target_id) = removed_runtime.runtime.mounted_target_id() {
        let mut error_text = String::new();
        let media = backend
            .remove_managed_disk_with_media(target_id, Some(&mut error_text))
            .ok_or_else(|| ApiError::new("delete-disk-failed", "删除磁盘失败", Some(error_text)))?;

        if removed_runtime.runtime.is_memory() {
            removed_runtime.runtime.restore_media(media);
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

#[cfg(test)]
mod tests {
    use super::run_with_timeout;
    use std::time::Duration;

    #[test]
    fn run_with_timeout_returns_the_result_before_the_deadline() {
        let result = run_with_timeout(Duration::from_secs(5), || 7u32);
        assert_eq!(result, Some(7));
    }

    #[test]
    fn run_with_timeout_returns_none_after_the_deadline() {
        let result = run_with_timeout(Duration::from_millis(50), || {
            std::thread::sleep(Duration::from_millis(400));
            1u32
        });
        assert_eq!(result, None);
    }
}
