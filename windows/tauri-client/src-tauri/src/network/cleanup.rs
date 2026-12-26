use std::sync::Mutex;

use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use host_runtime::session::SessionSlot;

use super::lock_network_client;

pub fn invalidate_runtime_by_key(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    key: &NetworkDiskKey,
    reason: &str,
) -> bool {
    let opened_session = take_opened_session(network_client_mutex, key);

    let mut changed = opened_session.is_some();
    for runtime in runtime_store.runtimes_mut() {
        let matches_key = runtime.server_url() == Some(key.server_url.as_str())
            && runtime.remote_disk_id() == Some(key.remote_disk_id.as_str());
        if !matches_key {
            continue;
        }

        changed |= invalidate_disk(backend, runtime, reason);
    }

    if let Some(opened_session) = opened_session {
        let _ = opened_session.session.close();
    }
    changed
}

pub fn set_network_runtime_invalid(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_id: &str,
    reason: &str,
) {
    if let Some(runtime) = runtime_store.find_runtime_mut(local_disk_id) {
        invalidate_disk(backend, runtime, reason);
    }
}

fn take_opened_session(
    network_client_mutex: &Mutex<NetworkClientState>,
    key: &NetworkDiskKey,
) -> Option<crate::state::network_client::OpenedNetworkDiskSession> {
    let mut client = lock_network_client(network_client_mutex);
    client.cancel_recovery(key);
    client.remove_opened_session(key)
}

pub fn close_opened_session_for_cleanup(
    network_client_mutex: &Mutex<NetworkClientState>,
    key: &NetworkDiskKey,
) {
    if let Some(opened) = take_opened_session(network_client_mutex, key) {
        let _ = opened.session.close();
    }
}

fn invalidate_disk(
    backend: &SessionSlot,
    runtime: &mut crate::state::disk_runtime::DiskRuntime,
    reason: &str,
) -> bool {
    if runtime.is_syncing() || runtime.adoption_pending() {
        return false;
    }
    if let Some(id) = runtime.mounted_device_id() {
        // 会话已经摘除，下一轮 reconcile 会继续回收尚未成功拆除的目标。
        if backend
            .remove_disk(id, backend_rust::RemovePolicy::Discard)
            .is_err()
        {
            return false;
        }
    }
    runtime.set_invalid(reason.to_owned());
    true
}
