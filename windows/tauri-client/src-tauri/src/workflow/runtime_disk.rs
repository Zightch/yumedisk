use std::sync::Mutex;

use backend_rust::BackendContext;

use crate::api_error::ApiError;
use crate::backend::disk_service;
use crate::network::runtime_flow;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::RemovedDiskRuntime;
use crate::state::network_client::NetworkClientState;

use super::network_runtime;

pub fn query_home_disk_list(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> disk_service::HomeDiskListSnapshot {
    network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);
    query_home_disk_list_without_sync(backend, runtime_store, network_client_mutex)
}

pub fn query_home_disk_list_without_sync(
    backend: &BackendContext,
    runtime_store: &DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> disk_service::HomeDiskListSnapshot {
    let mut snapshot = disk_service::query_home_disk_list(backend, runtime_store);
    let network_client = network_client_mutex
        .lock()
        .expect("network client mutex should not be poisoned");
    for disk in &mut snapshot.disks {
        if let DiskMediaConfig::Network {
            server_url,
            remote_disk_id,
            ..
        } = &disk.media
        {
            disk.reconnecting = network_client.is_reconnecting_for_disk(server_url, remote_disk_id);
        }
    }
    snapshot
}

/// 系统弹出后停泊在网络盘 runtime 上的介质：脏数据归零后销毁 cache、回到
/// 未挂载。由 runtime watcher 每拍调用一次，返回是否有状态变化。
pub fn finalize_syncing_runtimes(runtime_store: &mut DiskRuntimeStore) -> bool {
    let mut changed = false;

    for runtime in runtime_store.runtimes_mut() {
        if !runtime.is_syncing() {
            continue;
        }

        let drained = runtime
            .media
            .as_ref()
            .map(|media| !media.cache_busy())
            .unwrap_or(true);
        if !drained {
            continue;
        }

        runtime.take_media();
        runtime.set_unmounted();
        changed = true;
    }

    changed
}

/// 停止同步：丢弃停泊介质里的残余数据，回到未挂载。网络会话不动。
pub fn stop_disk_sync(
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
) -> Result<(), ApiError> {
    let runtime = runtime_store.find_runtime_mut(local_disk_id).ok_or_else(|| {
        ApiError::new(
            "disk-not-found",
            "磁盘不存在",
            Some(local_disk_id.to_string()),
        )
    })?;

    if !runtime.is_syncing() {
        return Err(ApiError::new(
            "disk-not-syncing",
            "磁盘当前没有待同步的数据",
            Some(local_disk_id.to_string()),
        ));
    }

    if let Some(media) = runtime.take_media() {
        /* 后台丢弃：停止不能等 cache worker 从远端调用里退出来。 */
        std::thread::spawn(move || {
            media.discard_pending();
            drop(media);
        });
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

pub fn mount_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
) -> Result<u32, ApiError> {
    network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);

    if runtime_store
        .find_runtime(local_disk_id)
        .ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(local_disk_id.to_string()),
            )
        })?
        .is_network()
    {
        return runtime_flow::mount_network_disk(
            backend,
            runtime_store,
            network_client_mutex,
            local_disk_id,
        );
    }

    disk_service::mount_local_disk(backend, runtime_store, local_disk_id)
}

pub fn eject_disk(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
    allow_cache_busy: bool,
) -> Result<(), ApiError> {
    network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);

    if runtime_store
        .find_runtime(local_disk_id)
        .ok_or_else(|| {
            ApiError::new(
                "disk-not-found",
                "磁盘不存在",
                Some(local_disk_id.to_string()),
            )
        })?
        .is_network()
    {
        return runtime_flow::eject_network_disk(
            backend,
            runtime_store,
            local_disk_id,
            network_client_mutex,
            allow_cache_busy,
        );
    }

    disk_service::eject_local_disk(backend, runtime_store, local_disk_id)
}

pub fn prepare_deleted_runtime(
    backend: &BackendContext,
    removed_runtime: &mut RemovedDiskRuntime,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> Result<(), ApiError> {
    if removed_runtime.runtime.is_syncing() {
        return Err(ApiError::new(
            "disk-syncing",
            "磁盘正在同步，暂不能删除",
            Some(removed_runtime.runtime.local_disk_id().to_string()),
        ));
    }

    if removed_runtime.runtime.is_network() {
        runtime_flow::prepare_deleted_network_runtime(
            backend,
            removed_runtime,
            network_client_mutex,
        )
    } else {
        disk_service::prepare_deleted_local_runtime(backend, removed_runtime)
    }
}

pub fn commit_deleted_runtime(
    removed_runtime: &RemovedDiskRuntime,
    network_client_mutex: &Mutex<NetworkClientState>,
) {
    if removed_runtime.runtime.is_network() {
        runtime_flow::commit_deleted_network_session(removed_runtime, network_client_mutex);
    }
}

#[cfg(test)]
mod tests {
    use std::sync::atomic::AtomicBool;
    use std::sync::atomic::Ordering;
    use std::sync::Arc;

    use backend_rust::BackendError;
    use backend_rust::Media;

    use super::finalize_syncing_runtimes;
    use super::stop_disk_sync;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStatus;
    use crate::state::disk_runtime::DiskRuntimeStore;

    struct FakeMedia {
        busy: bool,
        discarded: Arc<AtomicBool>,
        dropped: Arc<AtomicBool>,
    }

    impl Media for FakeMedia {
        fn size_bytes(&self) -> u64 {
            4096
        }

        fn read_locked(&self, _offset: u64, _buffer: &mut [u8]) -> Result<(), BackendError> {
            Ok(())
        }

        fn write_locked(&self, _offset: u64, _data: &[u8]) -> Result<(), BackendError> {
            Ok(())
        }

        fn cache_busy(&self) -> bool {
            self.busy
        }

        fn discard_pending(&self) {
            self.discarded.store(true, Ordering::SeqCst);
        }
    }

    impl Drop for FakeMedia {
        fn drop(&mut self) {
            self.dropped.store(true, Ordering::SeqCst);
        }
    }

    fn syncing_network_runtime(
        busy: bool,
    ) -> (DiskRuntime, Arc<AtomicBool>, Arc<AtomicBool>) {
        let discarded = Arc::new(AtomicBool::new(false));
        let dropped = Arc::new(AtomicBool::new(false));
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
        runtime.media = Some(Box::new(FakeMedia {
            busy,
            discarded: Arc::clone(&discarded),
            dropped: Arc::clone(&dropped),
        }));
        runtime.set_syncing();
        (runtime, discarded, dropped)
    }

    #[test]
    fn finalize_keeps_a_busy_media_syncing() {
        let (runtime, _discarded, dropped) = syncing_network_runtime(true);
        let mut store = DiskRuntimeStore::default();
        store.insert_runtime(runtime);

        assert!(!finalize_syncing_runtimes(&mut store));
        let runtime = store.find_runtime("disk-1").expect("runtime");
        assert!(runtime.is_syncing());
        assert!(runtime.media.is_some());
        assert!(!dropped.load(Ordering::SeqCst));
    }

    #[test]
    fn finalize_unmounts_a_drained_media() {
        let (runtime, _discarded, dropped) = syncing_network_runtime(false);
        let mut store = DiskRuntimeStore::default();
        store.insert_runtime(runtime);

        assert!(finalize_syncing_runtimes(&mut store));
        let runtime = store.find_runtime("disk-1").expect("runtime");
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
        assert!(runtime.media.is_none());
        assert!(dropped.load(Ordering::SeqCst));
    }

    #[test]
    fn stop_discards_the_parked_media_and_unmounts() {
        let (runtime, discarded, dropped) = syncing_network_runtime(true);
        let mut store = DiskRuntimeStore::default();
        store.insert_runtime(runtime);

        stop_disk_sync(&mut store, "disk-1").expect("stop");
        let runtime = store.find_runtime("disk-1").expect("runtime");
        assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
        assert!(runtime.media.is_none());
        assert!(discarded.load(Ordering::SeqCst));
        assert!(dropped.load(Ordering::SeqCst));
    }

    #[test]
    fn stop_rejects_a_disk_that_is_not_syncing() {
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
        runtime.set_unmounted();
        let mut store = DiskRuntimeStore::default();
        store.insert_runtime(runtime);

        let error = stop_disk_sync(&mut store, "disk-1").expect_err("not syncing");
        assert_eq!(error.code, "disk-not-syncing");
    }
}
