use std::time::Duration;

use backend_rust::Event;
use backend_rust::RemoveError;
use backend_rust::RemovePolicy;
use img_host::ImgHost;
use serde::Serialize;

use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use host_runtime::session::SessionSlot;
use host_runtime::session::remove_error_code;

const MEMORY_MEDIA_LOST_REASON: &str = "内存盘介质已丢失";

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
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime_store: &mut DiskRuntimeStore,
) -> BackendRuntimeSyncResult {
    let mut result = BackendRuntimeSyncResult::default();

    // 只在下一轮重试尚未取回的介质。Adopt 失败并不代表后端丢盘。
    let pending: Vec<_> = runtime_store
        .runtimes()
        .filter(|r| r.adoption_pending())
        .filter_map(DiskRuntime::mounted_device_id)
        .collect();
    for id in pending {
        if let Ok(removed) = backend.remove_disk(id, RemovePolicy::Adopt)
            && removed
            && let Some(runtime) = runtime_store.find_runtime_mut_by_device_id(id)
        {
            result.runtime_changed |= finish_removed_media(runtime, img_host);
        }
    }

    while let Some(event) = backend.next_event(Duration::ZERO) {
        match event {
            Event::SessionBroken { status } => {
                #[cfg(target_os = "windows")]
                crate::diagnostics::record_appkernel_session_broken(status);
                backend.close();
                result.runtime_changed |= apply_session_broken(runtime_store, img_host);
                result.app_session_failed = Some(session_broken_failure_text(status));
            }
            /* StopRequest 只表示 BackendRust 已接管 staging 做可逆准备；成功移除
            由随后的 DeviceRemoved 完成，失败由 BackendRust 回滚到挂载状态。
            StopResult 的裁决写回也由 BackendRust 内部完成，宿主无需改本地状态。 */
            Event::StopRequest { .. } | Event::StopResult { .. } => {}
            Event::DeviceRemoved { disk } => {
                result.runtime_changed |=
                    apply_device_removed_with(runtime_store, disk.device_id(), img_host, |_| {
                        disk.remove(RemovePolicy::Adopt)
                    });
            }
        }
    }

    result
}

/* 系统侧（任务栏“安全删除硬件”/设备管理器弹出）把 target 的设备移除了。
系统只负责把设备摘掉，AppKernel 里的盘和介质还归应用所有：这里按正常
拔出的顺序把 target 释放掉，再把 runtime 转回未挂载，否则 target 槽位
和介质句柄会一直挂着，磁盘无法重新挂载。 */
fn apply_device_removed_with<M>(
    runtime_store: &mut DiskRuntimeStore,
    device_id: u32,
    img_host: &ImgHost,
    remove: M,
) -> bool
where
    M: FnOnce(u32) -> Result<bool, RemoveError>,
{
    let Some(runtime) = runtime_store.find_runtime_mut_by_device_id(device_id) else {
        return false;
    };
    match remove(device_id) {
        Ok(_) => finish_removed_media(runtime, img_host),
        Err(error) => {
            runtime.defer_adoption();
            eprintln!(
                "remove devid deferred: devid={device_id}, reason={}",
                remove_error_code(&error)
            );
            false
        }
    }
}

fn finish_removed_media(runtime: &mut DiskRuntime, img_host: &ImgHost) -> bool {
    if runtime.is_memory() {
        // Application keeps the single-disk Media for later remount.
        runtime.set_unmounted();
        return true;
    }
    if runtime.is_network() {
        if runtime
            .held_media()
            .is_some_and(|media| DiskRuntime::needs_sync(media.as_ref()))
        {
            // Disk is gone; application still holds Media to drain adopt/cache.
            runtime.set_syncing();
            return true;
        }
        runtime.take_media();
        runtime.set_network_unmounted(runtime.capacity_bytes(), runtime.source_read_only());
        return true;
    }
    runtime.take_media();
    let Some(file_path) = runtime.file_path().map(str::to_string) else {
        return false;
    };
    match crate::backend::media::probe_file_media(img_host, &file_path) {
        Ok(probe) => runtime.set_file_unmounted(probe.capacity_bytes, probe.read_only),
        Err(_) => runtime.set_file_unmounted(0, false),
    }
    true
}

fn session_broken_failure_text(status: i32) -> String {
    format!("Backend 会话已失效 ({})", format_status_hex(status))
}

fn apply_session_broken(runtime_store: &mut DiskRuntimeStore, img_host: &ImgHost) -> bool {
    let mut changed = false;

    for runtime in runtime_store.runtimes_mut() {
        if runtime.mounted_device_id().is_none() {
            continue;
        }

        changed |= detach_runtime_after_backend_loss(runtime, img_host);
    }

    changed
}

fn detach_runtime_after_backend_loss(runtime: &mut DiskRuntime, img_host: &ImgHost) -> bool {
    if runtime.is_network() {
        runtime.take_media();
        runtime.set_network_unmounted(runtime.capacity_bytes(), runtime.source_read_only());
        return true;
    }

    if runtime.is_memory() {
        runtime.set_invalid(MEMORY_MEDIA_LOST_REASON.to_string());
        return true;
    }

    runtime.take_media();
    let Some(file_path) = runtime.file_path().map(str::to_string) else {
        return false;
    };

    match crate::backend::media::probe_file_media(img_host, &file_path) {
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
    use std::sync::Arc;
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    use img_host::ImgHost;

    use super::MEMORY_MEDIA_LOST_REASON;
    use super::apply_device_removed_with;
    use super::apply_session_broken;
    use super::session_broken_failure_text;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStatus;
    use crate::state::disk_runtime::DiskRuntimeStore;

    #[test]
    fn device_removed_unmounts_mounted_file_runtime() {
        let img_host = ImgHost::empty();
        let file_path = create_temp_raw_file(4096);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_file(
            "disk-1".to_string(),
            "file-disk".to_string(),
            false,
            false,
            file_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { device_id: 7 },
            None,
        ));

        let mut remove_called = false;
        let changed = apply_device_removed_with(&mut runtime_store, 7, &img_host, |_device_id| {
            remove_called = true;
            Ok(true)
        });

        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert!(remove_called);
        assert!(changed);
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);

        let _ = fs::remove_file(file_path);
    }

    #[test]
    fn device_removed_keeps_memory_media() {
        let img_host = ImgHost::empty();
        let mut runtime = DiskRuntime::new_memory(
            "disk-1".to_string(),
            "memory-disk".to_string(),
            false,
            false,
            crate::state::disk_runtime::MemoryMediaKind::DenseMem,
            4096,
            Arc::new(host_media::SparseMemoryMedia::new(4096)),
        );
        runtime
            .held_media()
            .expect("memory media")
            .write_at(0, b"retained")
            .expect("write memory media");
        runtime.set_mounted(7);

        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(runtime);

        let changed = apply_device_removed_with(&mut runtime_store, 7, &img_host, |_device_id| {
            Ok(true)
        });

        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert!(changed);
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
        let mut buffer = [0u8; 8];
        runtime
            .held_media()
            .expect("memory media should be restored to the runtime")
            .read_at(0, &mut buffer)
            .expect("read memory media");
        assert_eq!(&buffer, b"retained");
    }

    #[test]
    fn device_removed_failure_retains_binding_until_adopt_succeeds() {
        let img_host = ImgHost::empty();
        let mut runtime = DiskRuntime::new_memory(
            "disk-1".to_string(),
            "memory-disk".to_string(),
            false,
            false,
            crate::state::disk_runtime::MemoryMediaKind::DenseMem,
            4096,
            Arc::new(host_media::SparseMemoryMedia::new(4096)),
        );
        runtime.set_mounted(7);

        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(runtime);

        let changed = apply_device_removed_with(&mut runtime_store, 7, &img_host, |_device_id| {
            Err(backend_rust::RemoveError::RemoveFailed(
                0x8000_0011u32 as i32,
            ))
        });

        assert!(!changed);
        let runtime = runtime_store.find_runtime("disk-1").unwrap();
        assert!(runtime.adoption_pending());
        assert_eq!(runtime.mounted_device_id(), Some(7));
        assert!(apply_device_removed_with(
            &mut runtime_store,
            7,
            &img_host,
            |_| Ok(true)
        ));
        let runtime = runtime_store.find_runtime("disk-1").unwrap();
        assert!(!runtime.adoption_pending());
        assert!(runtime.held_media().is_some());
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    }

    #[test]
    fn device_removed_parks_network_media_with_unflushed_cache() {
        let img_host = ImgHost::empty();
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
            false,
        );
        runtime.restore_media(Arc::new(BusyMedia));
        runtime.set_mounted(9);

        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(runtime);

        let changed = apply_device_removed_with(&mut runtime_store, 9, &img_host, |_device_id| {
            Ok(true)
        });

        assert!(changed);
        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Syncing);
        assert!(runtime.held_media().is_some());
    }

    #[test]
    fn session_broken_detaches_mounted_runtimes_by_media_kind() {
        let img_host = ImgHost::empty();
        let file_path = create_temp_raw_file(4096);
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_memory(
            "disk-1".to_string(),
            "memory-disk".to_string(),
            false,
            false,
            crate::state::disk_runtime::MemoryMediaKind::DenseMem,
            4096,
            Arc::new(host_media::SparseMemoryMedia::new(4096)),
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
            file_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { device_id: 5 },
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
            false,
        ));
        runtime_store
            .find_runtime_mut("disk-3")
            .expect("network runtime should exist")
            .set_mounted(9);

        let changed = apply_session_broken(&mut runtime_store, &img_host);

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
    fn session_broken_failure_text_uses_status_hex() {
        let text = session_broken_failure_text(-1073741823);

        assert_eq!(text, "Backend 会话已失效 (0xC0000001)");
    }

    #[test]
    fn device_removed_keeps_missing_file_unmounted() {
        let img_host = ImgHost::empty();
        let missing_path = unique_temp_path("missing-runtime.raw");
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_file(
            "disk-1".to_string(),
            "file-disk".to_string(),
            false,
            false,
            missing_path.display().to_string(),
            4096,
            false,
            DiskRuntimeStatus::Mounted { device_id: 11 },
            None,
        ));

        let changed = apply_device_removed_with(&mut runtime_store, 11, &img_host, |_device_id| {
            Ok(true)
        });

        let runtime = runtime_store
            .find_runtime("disk-1")
            .expect("runtime should exist");
        assert!(changed);
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    }

    struct BusyMedia;

    impl byteio::ByteIo for BusyMedia {
        fn size_bytes(&self) -> u64 {
            4096
        }
        fn read_at(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), byteio::Status> {
            buffer.fill(0);
            Ok(())
        }
        fn write_at(&self, _offset: u64, _data: &[u8]) -> Result<(), byteio::Status> {
            Ok(())
        }
        fn fill_range(&self, offset: u64, length: u64, _: u8) -> Result<(), byteio::Status> {
            byteio::validate_range(self.size_bytes(), offset, length)
        }
        fn flush(&self) -> Result<(), byteio::Status> {
            Ok(())
        }
    }

    impl backend_rust::DiskCallbacks for BusyMedia {
        fn cache_busy(&self) -> bool {
            true
        }
    }

    impl host_media::Media for BusyMedia {}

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
