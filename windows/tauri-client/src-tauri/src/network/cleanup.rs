use std::sync::Mutex;

use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use backend_rust::BackendContext;

use super::lock_network_client;
use super::session_ops;

pub fn invalidate_runtime_by_key(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    key: &NetworkDiskKey,
    reason: &str,
) {
    let opened_session = {
        let mut network_client = lock_network_client(network_client_mutex);
        network_client.cancel_recovery(key);
        network_client.remove_opened_session(key)
    };

    for runtime in runtime_store.runtimes_mut() {
        let matches_key = runtime.server_url() == Some(key.server_url.as_str())
            && runtime.remote_disk_id() == Some(key.remote_disk_id.as_str());
        if !matches_key {
            continue;
        }

        /* 同步中的盘停泊着待提交数据：失效清理不能把它拿走，等同步完成或
           用户点“停止”。 */
        if runtime.is_syncing() {
            continue;
        }

        if let Some(device_id) = runtime.mounted_device_id() {
            let mut error_text = String::new();
            /* 失效清理属于非安全删除：会话已经不可用，不能假装接管成功，
               直接按 Discard 收口。 */
            if let Ok(media) = backend
                .cold_eject_managed_disk_with_media(device_id, Some(&mut error_text))
            {
                drop(media);
            }
        }
        runtime.set_invalid(reason.to_string());
    }

    if let Some(opened_session) = opened_session {
        session_ops::unregister_session(network_client_mutex, opened_session.logical_session_id);
    }
}

pub fn invalidate_runtime_by_local_disk_id(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
    reason: &str,
) -> bool {
    let Some((server_url, remote_disk_id)) = runtime_store
        .find_runtime(local_disk_id)
        .and_then(|runtime| runtime.network_key())
    else {
        return false;
    };

    let key = NetworkDiskKey::new(server_url, remote_disk_id);
    invalidate_runtime_by_key(backend, runtime_store, network_client_mutex, &key, reason);

    true
}

pub fn set_network_runtime_invalid(
    backend: &BackendContext,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
    reason: &str,
) {
    if let Some(runtime) = runtime_store.find_runtime_mut(local_disk_id) {
        if runtime.is_syncing() {
            return;
        }
        detach_managed_disk_if_mounted(backend, runtime);
        runtime.set_invalid(reason.to_string());
    }
}

pub fn close_opened_session_for_cleanup(
    network_client_mutex: &Mutex<NetworkClientState>,
    key: &NetworkDiskKey,
) -> bool {
    let opened_session = {
        let mut network_client = lock_network_client(network_client_mutex);
        network_client.cancel_recovery(key);
        network_client.remove_opened_session(key)
    };
    if let Some(opened_session) = opened_session {
        session_ops::unregister_session(network_client_mutex, opened_session.logical_session_id);
    }
    true
}

fn detach_managed_disk_if_mounted(
    backend: &BackendContext,
    runtime: &mut crate::state::disk_runtime::DiskRuntime,
) {
    let Some(device_id) = runtime.mounted_device_id() else {
        return;
    };

    let mut error_text = String::new();
    /* 失效清理不接管 staging：按冷拔 Discard 收口。 */
    if let Ok(media) =
        backend.cold_eject_managed_disk_with_media(device_id, Some(&mut error_text))
    {
        drop(media);
    }
}
