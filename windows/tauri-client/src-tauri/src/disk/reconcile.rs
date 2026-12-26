//! Single reconcile entry for backend events, network events and syncing runtimes.

use std::sync::Mutex;

use img_host::ImgHost;

use crate::backend::session_slot::SessionSlot;
use crate::network::event_reconciler;
use crate::state::client_state::ClientState;
use crate::state::disk_catalog::DiskCatalogState;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;

use super::dto::ReconcileOutcome;

fn reconcile_runtime_state(
    backend: &SessionSlot,
    img_host: &ImgHost,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
) -> ReconcileOutcome {
    let backend_result = super::backend_runtime::sync_runtime_state(backend, img_host, runtime_store);
    let network_changed =
        event_reconciler::sync_pending_events(backend, runtime_store, network_client_mutex);
    let syncing_changed = finalize_syncing_runtimes(runtime_store);

    ReconcileOutcome {
        changed: backend_result.runtime_changed || network_changed || syncing_changed,
        app_session_failed: backend_result.app_session_failed,
    }
}

pub(crate) fn reconcile_locked(
    state: &ClientState,
    disk_catalog: &mut DiskCatalogState,
) -> ReconcileOutcome {
    let outcome = reconcile_runtime_state(
        &state.backend,
        &state.img_host,
        disk_catalog.runtime_store_mut(),
        &state.network_client,
    );
    if outcome.changed {
        state.set_pending_runtime_disks_changed();
    }
    if let Some(status_text) = outcome.app_session_failed.clone() {
        state.set_pending_app_session_failed(status_text);
    }
    outcome
}

/// 系统弹出后停泊在网络盘 runtime 上的介质：脏数据归零后销毁 cache、回到
/// 未挂载。由 reconcile 每拍调用一次，返回是否有状态变化。
pub(super) fn finalize_syncing_runtimes(runtime_store: &mut DiskRuntimeStore) -> bool {
    let mut changed = false;

    for runtime in runtime_store.runtimes_mut() {
        if !runtime.is_syncing() {
            continue;
        }

        /* 双轨判据：cache 的脏块和接管缓冲都排空才算同步结束。 */
        let drained = runtime
            .media
            .as_ref()
            .map(|media| !media.cache_busy() && media.adopted_count() == 0)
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
