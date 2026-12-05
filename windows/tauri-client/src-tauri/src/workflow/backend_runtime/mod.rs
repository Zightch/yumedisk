use backend_rust::BackendContext;
use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskEventType;
use backend_rust::ManagedDiskResponse;
use backend_rust::ManagedDiskResponseType;
use backend_rust::ManagedSessionNotice;
use backend_rust::ManagedSessionNoticeType;
use backend_rust::STOP_ADOPT_TIMEOUT;
use backend_rust::StopSettleOutcome;
use serde::Serialize;

use crate::backend::persistence_service;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;

const MEMORY_MEDIA_LOST_REASON: &str = "内存盘介质已丢失";
const STOP_ACK_LOST_REASON: &str = "系统弹出确认失败，磁盘已停用";

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct BackendRuntimeSyncResult {
    pub runtime_changed: bool,
    pub app_session_failed: Option<String>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct AppSessionRuntimeEvent {
    pub phase: String,
    pub status_text: String,
}

pub const APP_SESSION_RUNTIME_CHANGED_EVENT: &str = "app-session-runtime-changed";

pub fn sync_runtime_state(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
) -> BackendRuntimeSyncResult {
    let mut result = BackendRuntimeSyncResult::default();

    drain_disk_responses(backend, runtime_store, &mut result);
    result.runtime_changed |= drain_disk_events(backend, runtime_store);
    drain_session_notices(backend, runtime_store, &mut result);

    result
}

fn drain_disk_responses(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    result: &mut BackendRuntimeSyncResult,
) {
    while let Some(response) = backend.poll_managed_disk_response() {
        result.runtime_changed |= apply_disk_response(runtime_store, &response);
    }
}

fn drain_disk_events(backend: &BackendContext, runtime_store: &mut DiskRuntimeStore) -> bool {
    let mut changed = false;

    while let Some(event) = backend.poll_managed_disk_event() {
        changed |= apply_disk_event(backend, runtime_store, &event);
    }

    changed
}

fn drain_session_notices(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    result: &mut BackendRuntimeSyncResult,
) {
    let mut broken_status_text = None;

    while let Some(notice) = backend.poll_managed_session_notice() {
        if let Some(status_text) = map_session_notice_failure_text(&notice) {
            #[cfg(target_os = "windows")]
            crate::diagnostics::record_appkernel_session_broken(notice.status);
            broken_status_text = Some(status_text);
        }
    }

    if let Some(status_text) = broken_status_text {
        backend.close();
        result.runtime_changed |= apply_session_broken(runtime_store);
        result.app_session_failed = Some(status_text);
    }
}

fn apply_disk_response(
    runtime_store: &mut DiskRuntimeStore,
    response: &ManagedDiskResponse,
) -> bool {
    match response.response_type {
        ManagedDiskResponseType::DiskRemoved => {
            let Some(runtime) = runtime_store.find_runtime_mut_by_target_id(response.target_id)
            else {
                return false;
            };
            detach_runtime_after_backend_loss(runtime)
        }
        ManagedDiskResponseType::DiskOnline
        | ManagedDiskResponseType::WriteFinalCommitted
        | ManagedDiskResponseType::WriteFinalRejected => false,
    }
}

fn apply_disk_event(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    event: &ManagedDiskEvent,
) -> bool {
    match event.event_type {
        ManagedDiskEventType::Reserved0 => false,
        ManagedDiskEventType::TargetRemoved => {
            apply_target_removed(backend, runtime_store, event.target_id, false, 0)
        }
        /* 系统弹出：驱动已经等在途写排空，接管成功并回 ack 后它才完成 SRB。 */
        ManagedDiskEventType::StopPending => {
            apply_target_removed(
                backend,
                runtime_store,
                event.target_id,
                true,
                event.attempt,
            )
        }
    }
}

/* 系统侧（任务栏“安全删除硬件”/设备管理器弹出）把 target 的设备移除了。
   系统只负责把设备摘掉，AppKernel 里的盘和介质还归应用所有：这里按正常
   拔出的顺序把 target 释放掉，再把 runtime 转回未挂载，否则 target 槽位
   和介质句柄会一直挂着，磁盘无法重新挂载。 */
fn apply_target_removed(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    target_id: u32,
    acknowledge_adopt: bool,
    attempt: u32,
) -> bool {
    apply_target_removed_with(
        runtime_store,
        target_id,
        |_target_id| {
            if acknowledge_adopt {
                AdoptAction::Settled(backend.settle_stop_pending(
                    target_id,
                    attempt,
                    STOP_ADOPT_TIMEOUT,
                ))
            } else {
                /* 非 STOP 的 target 移除没有驱动在等 ack，只把 staging 交给
                   media，避免记录跟着 runtime 一起消失。 */
                let _ = backend.adopt_managed_disk_staging(target_id, STOP_ADOPT_TIMEOUT);
                AdoptAction::None
            }
        },
        /* 删盘入口自己也接管 staging（见 `release_disk_media`）；上面已经
           先把记录取空，所以这里拿到的是空集合，不会双 adopt。 */
        |target_id| backend.remove_managed_disk_with_media(target_id, None),
    )
}

enum AdoptAction {
    None,
    Settled(StopSettleOutcome),
}

/* 宿主只决定三种 settle 结果怎么落到本地状态，adopt/ack/remove 都从闭包
   注入，测试不需要打开 AppKernel 会话。 */
fn apply_target_removed_with<A, M>(
    runtime_store: &mut DiskRuntimeStore,
    target_id: u32,
    adopt: A,
    remove: M,
) -> bool
where
    A: FnOnce(u32) -> AdoptAction,
    M: FnOnce(u32) -> Result<Option<Box<dyn backend_rust::Media>>, backend_rust::RemoveError>,
{
    let Some(local_disk_id) = runtime_store
        .find_runtime_mut_by_target_id(target_id)
        .map(|runtime| runtime.local_disk_id().to_string())
    else {
        return false;
    };

    match adopt(target_id) {
        /* 接管失败：驱动会让弹出失败、target 保留，这里也不能改动应用状态。 */
        AdoptAction::Settled(StopSettleOutcome::Rejected) => return false,
        AdoptAction::Settled(StopSettleOutcome::AckLost) => {
            /* ack 没送到驱动，但 staging 已经移进 media。驱动会按弹出失败
               保留 target；继续挂载会让独立缓冲和后续写落到同一 offset。 */
            eprintln!("stop-pending ack failed: target={target_id}, disk disabled");
            let media = removed_media_or_log(target_id, remove(target_id));
            return abandon_after_lost_ack(runtime_store, &local_disk_id, media);
        }
        AdoptAction::Settled(StopSettleOutcome::Adopted { .. }) | AdoptAction::None => {}
    }

    let media = removed_media_or_log(target_id, remove(target_id));
    finish_removed_media(runtime_store, &local_disk_id, media)
}

/// 拆除失败时没有介质可归还，按旧口径当作后端丢失处理；这里只补一行日志。
/// `Ok(None)`（目标已不存在/介质已被接管走）同样按没有介质处理。
fn removed_media_or_log(
    target_id: u32,
    result: Result<Option<Box<dyn backend_rust::Media>>, backend_rust::RemoveError>,
) -> Option<Box<dyn backend_rust::Media>> {
    match result {
        Ok(media) => media,
        Err(error) => {
            eprintln!(
                "remove target failed: target={target_id}, reason={}",
                error.as_code()
            );
            None
        }
    }
}

fn finish_removed_media(
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
    media: Option<Box<dyn backend_rust::Media>>,
) -> bool {
    let Some(runtime) = runtime_store.find_runtime_mut(local_disk_id) else {
        return true;
    };

    match media {
        Some(media) if runtime.is_memory() => {
            runtime.restore_media(media);
            runtime.set_unmounted();
            true
        }
        /* 网络盘的 cache 里还有已 ack、未写到远端的脏块：把介质停泊在
           runtime 上，让它继续提交；磁盘进入“同步中”。 */
        Some(media) if runtime.is_network() && (media.cache_busy() || media.adopted_count() > 0) => {
            runtime.restore_media(media);
            runtime.set_syncing();
            true
        }
        Some(media) => {
            drop(media);
            detach_runtime_after_backend_loss(runtime)
        }
        /* 应用这一侧已经拿不到介质了，只能按后端丢失处理。 */
        None => detach_runtime_after_backend_loss(runtime),
    }
}

/* ack 丢失后的收尾：staging 已经被移进 media，驱动却按弹出失败保留 target。
   先释放 target，再把盘和介质标成不可用，避免后续写与独立缓冲落到同一 offset。 */
fn abandon_after_lost_ack(
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
    media: Option<Box<dyn backend_rust::Media>>,
) -> bool {
    let Some(runtime) = runtime_store.find_runtime_mut(local_disk_id) else {
        return false;
    };

    mark_unusable_after_lost_ack(runtime, media);
    true
}

fn mark_unusable_after_lost_ack(
    runtime: &mut DiskRuntime,
    media: Option<Box<dyn backend_rust::Media>>,
) {
    /* 网络盘的接管记录还在介质里，停泊后继续写回远端；其它介质没有写回
       队列，只能停用。 */
    if runtime.is_network() {
        if let Some(media) = media {
            runtime.restore_media(media);
            runtime.set_syncing();
            return;
        }
    }

    runtime.set_invalid(STOP_ACK_LOST_REASON.to_string());
}

fn map_session_notice_failure_text(notice: &ManagedSessionNotice) -> Option<String> {
    match notice.notice_type {
        ManagedSessionNoticeType::Broken => Some(format!(
            "Backend 会话已失效 ({})",
            format_status_hex(notice.status)
        )),
    }
}

fn apply_session_broken(runtime_store: &mut DiskRuntimeStore) -> bool {
    let mut changed = false;

    for runtime in runtime_store.runtimes_mut() {
        if runtime.mounted_target_id().is_none() {
            continue;
        }

        changed |= detach_runtime_after_backend_loss(runtime);
    }

    changed
}

fn detach_runtime_after_backend_loss(runtime: &mut DiskRuntime) -> bool {
    if runtime.is_network() {
        runtime.set_network_unmounted(runtime.capacity_bytes(), runtime.source_read_only());
        return true;
    }

    if runtime.is_memory() {
        runtime.set_invalid(MEMORY_MEDIA_LOST_REASON.to_string());
        return true;
    }

    let Some(file_path) = runtime.file_path().map(str::to_string) else {
        return false;
    };

    match persistence_service::probe_raw_file_media(&file_path) {
        Ok(probe) => runtime.set_file_unmounted(probe.capacity_bytes, probe.read_only),
        Err(_) => runtime.set_file_unmounted(0, false),
    }
    true
}

fn format_status_hex(status: i32) -> String {
    format!("0x{:08X}", status as u32)
}

#[cfg(test)]
mod tests {
    use std::fs;
    use std::path::PathBuf;
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    use backend_rust::ManagedDiskResponseType;
    use backend_rust::ManagedSessionNoticeType;

    use super::AdoptAction;
    use super::MEMORY_MEDIA_LOST_REASON;
    use super::apply_disk_response;
    use super::apply_session_broken;
    use super::apply_target_removed_with;
    use super::map_session_notice_failure_text;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStatus;
    use crate::state::disk_runtime::DiskRuntimeStore;

    #[test]
    fn disk_removed_response_unmounts_mounted_file_runtime() {
        let file_path = create_temp_raw_file(4096);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_file(
            "disk-1".to_string(),
            "file-disk".to_string(),
            false,
            false,
            0,
            file_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { target_id: 7 },
            None,
        ));

        let changed = apply_disk_response(
            &mut runtime_store,
            &backend_rust::ManagedDiskResponse {
                response_type: ManagedDiskResponseType::DiskRemoved,
                target_id: 7,
                disk_runtime_id: 0,
                event_id: 0,
                total_seq: 0,
                flags: 0,
                status: 0,
            },
        );

        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert!(changed);
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);

        let _ = fs::remove_file(file_path);
    }

    #[test]
    fn session_broken_detaches_mounted_runtimes_by_media_kind() {
        let file_path = create_temp_raw_file(4096);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_memory(
            "disk-1".to_string(),
            "memory-disk".to_string(),
            false,
            false,
            0,
            crate::state::disk_runtime::MemoryMediaKind::DenseMem,
            4096,
            Box::new(crate::backend::sparse_memory_media::SparseMemoryMedia::new(4096)),
        ));
        runtime_store
            .find_runtime_mut("disk-1")
            .expect("memory runtime should exist")
            .set_mounted(3);
        runtime_store.insert_runtime(DiskRuntime::new_file(
            "disk-2".to_string(),
            "file-disk".to_string(),
            false,
            false,
            0,
            file_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { target_id: 5 },
            None,
        ));
        runtime_store.insert_runtime(DiskRuntime::new_network(
            "disk-3".to_string(),
            "network-disk".to_string(),
            false,
            "127.0.0.1:9003".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        ));
        runtime_store
            .find_runtime_mut("disk-3")
            .expect("network runtime should exist")
            .set_mounted(9);

        let changed = apply_session_broken(&mut runtime_store);

        let memory_runtime = runtime_store
            .find_runtime("disk-1")
            .expect("memory runtime should exist");
        let file_runtime = runtime_store
            .find_runtime("disk-2")
            .expect("file runtime should exist");
        let network_runtime = runtime_store
            .find_runtime("disk-3")
            .expect("network runtime should exist");

        assert!(changed);
        assert_eq!(
            memory_runtime.status(),
            &DiskRuntimeStatus::Invalid {
                reason: MEMORY_MEDIA_LOST_REASON.to_string(),
            }
        );
        assert_eq!(file_runtime.status(), &DiskRuntimeStatus::Unmounted);
        assert_eq!(network_runtime.status(), &DiskRuntimeStatus::Unmounted);

        let _ = fs::remove_file(file_path);
    }

    #[test]
    fn session_notice_failure_text_uses_status_hex() {
        let text = map_session_notice_failure_text(&backend_rust::ManagedSessionNotice {
            notice_type: ManagedSessionNoticeType::Broken,
            flags: 0,
            status: -1073741823,
        })
        .expect("broken notice should map to failure text");

        assert_eq!(text, "Backend 会话已失效 (0xC0000001)");
    }

    #[test]
    fn disk_removed_response_keeps_missing_file_unmounted() {
        let missing_path = unique_temp_path("missing-runtime.raw");
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_file(
            "disk-1".to_string(),
            "file-disk".to_string(),
            false,
            false,
            0,
            missing_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { target_id: 11 },
            None,
        ));

        let changed = apply_disk_response(
            &mut runtime_store,
            &backend_rust::ManagedDiskResponse {
                response_type: ManagedDiskResponseType::DiskRemoved,
                target_id: 11,
                disk_runtime_id: 0,
                event_id: 0,
                total_seq: 0,
                flags: 0,
                status: 0,
            },
        );

        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert!(changed);
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    }


    #[test]
    fn adopt_failure_keeps_the_mounted_target() {
        let file_path = create_temp_raw_file(4096);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_file(
            "disk-1".to_string(),
            "file-disk".to_string(),
            false,
            false,
            0,
            file_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { target_id: 7 },
            None,
        ));

        /* target 真实存在，media 的 adopt_pending 返回 Err：settle 得到
           Rejected，调用方必须保留挂载状态且不再尝试 remove。 */
        let mut remove_called = false;
        let changed = apply_target_removed_with(
            &mut runtime_store,
            7,
            |_target_id| {
                AdoptAction::Settled(backend_rust::StopSettleOutcome::Rejected)
            },
            |_target_id| {
                remove_called = true;
                Ok(None)
            },
        );

        assert!(!changed);
        assert!(!remove_called);
        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Mounted { target_id: 7 });

        let _ = fs::remove_file(file_path);
    }

    #[test]
    fn lost_ack_with_failed_remove_invalidates_file_runtime() {
        let file_path = create_temp_raw_file(4096);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_file(
            "disk-1".to_string(),
            "file-disk".to_string(),
            false,
            false,
            0,
            file_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { target_id: 7 },
            None,
        ));

        /* ack 丢失后 remove 也失败（media 返回 None），盘必须停用。 */
        let changed = apply_target_removed_with(
            &mut runtime_store,
            7,
            |_target_id| {
                AdoptAction::Settled(backend_rust::StopSettleOutcome::AckLost)
            },
            |_target_id| Ok(None),
        );

        assert!(changed);
        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert!(matches!(runtime.status(), DiskRuntimeStatus::Invalid { .. }));
        assert!(runtime.media.is_none());

        let _ = fs::remove_file(file_path);
    }

    #[test]
    fn lost_stop_ack_keeps_network_media_syncing() {
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "zydn://127.0.0.1:9001".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            true,
            false,
            false,
            0,
            false,
        );
        runtime.set_mounted(7);

        /* 通过 apply 路径验证网络盘在 ack 丢失 + remove 成功后停泊：
           media 仍在、状态是 Syncing，而不是 Invalid。 */
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(runtime);
        let changed = apply_target_removed_with(
            &mut runtime_store,
            7,
            |_target_id| {
                AdoptAction::Settled(backend_rust::StopSettleOutcome::AckLost)
            },
            |_target_id| Ok(Some(Box::new(IdleMedia))),
        );

        assert!(changed);
        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Syncing);
        assert!(runtime.media.is_some());
    }

    struct IdleMedia;

    impl backend_rust::Media for IdleMedia {
        fn size_bytes(&self) -> u64 {
            4096
        }

        fn read_locked(
            &self,
            _offset: u64,
            _buffer: &mut [u8],
        ) -> Result<(), backend_rust::BackendError> {
            Ok(())
        }

        fn write_locked(
            &self,
            _offset: u64,
            _data: &[u8],
        ) -> Result<(), backend_rust::BackendError> {
            Ok(())
        }
    }

    fn create_temp_raw_file(size_bytes: u64) -> PathBuf {
        let path = unique_temp_path("backend-runtime.raw");
        let file = std::fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&path)
            .expect("temp raw file should create");
        file.set_len(size_bytes)
            .expect("temp raw file size should be set");
        path
    }

    fn unique_temp_path(file_name: &str) -> PathBuf {
        let nonce = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("system time should be after unix epoch")
            .as_nanos();
        std::env::temp_dir().join(format!("yumedisk-{}-{}", nonce, file_name))
    }
}
