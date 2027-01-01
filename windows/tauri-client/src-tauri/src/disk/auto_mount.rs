//! Single backend owner for auto-mount decisions and execution.

use std::sync::Mutex;

use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::state::disk_catalog::DiskCatalogState;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::network_client::NetworkClientState;
use host_runtime::session::SessionSlot;

use super::mount::mount_from_catalog;

#[derive(Debug)]
pub enum AutoMountOutcome {
    Mounted,
    Skipped,
    Failed(ApiError),
}

/// 首次 app session ready 后执行一次自动挂载；托盘重新显示或再次收到 ready
/// 不会重新触发。
pub fn run_initial_auto_mount_once(state: &ClientState) -> bool {
    if !state.claim_initial_auto_mount() {
        return false;
    }

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    let outcome = super::reconcile::reconcile_locked(state, &mut disk_catalog);
    if outcome.changed {
        let _ = persistence_service::save_client_state(
            &state.backend,
            disk_catalog.runtime_store_mut(),
        );
    }

    let candidate_ids = disk_catalog
        .runtime_store()
        .runtimes()
        .filter(|runtime| auto_mount_eligible(runtime.auto_mount(), runtime.status()))
        .map(|runtime| runtime.local_disk_id().to_string())
        .collect::<Vec<_>>();

    drop(disk_catalog);
    let mut mounted_any = false;
    for local_disk_id in candidate_ids {
        match try_auto_mount(
            &state.backend,
            &state.img_host,
            &state.disk_catalog,
            &state.network_client,
            &local_disk_id,
        ) {
            AutoMountOutcome::Mounted => {
                mounted_any = true;
            }
            AutoMountOutcome::Skipped => {}
            AutoMountOutcome::Failed(error) => {
                eprintln!(
                    "auto-mount failed: disk={} error={}",
                    local_disk_id, error.message
                );
            }
        }
    }

    mounted_any
}

/// 恢复完成后的自动挂载与首次自动挂载共用的唯一入口。
pub fn try_auto_mount(
    backend: &SessionSlot,
    img_host: &img_host::ImgHost,
    catalog: &Mutex<DiskCatalogState>,
    network_client_mutex: &Mutex<NetworkClientState>,
    local_disk_id: &str,
) -> AutoMountOutcome {
    let guard = catalog.lock().expect("disk catalog");
    let Some(runtime) = guard.runtime_store().find_runtime(local_disk_id) else {
        return AutoMountOutcome::Skipped;
    };
    if !auto_mount_eligible(runtime.auto_mount(), runtime.status()) {
        return AutoMountOutcome::Skipped;
    }

    match mount_from_catalog(
        backend,
        img_host,
        catalog,
        guard,
        network_client_mutex,
        local_disk_id,
        false,
    ) {
        Ok(_) => AutoMountOutcome::Mounted,
        Err(error) => AutoMountOutcome::Failed(error),
    }
}

fn auto_mount_eligible(auto_mount: bool, status: &DiskRuntimeStatus) -> bool {
    auto_mount && matches!(status, DiskRuntimeStatus::Unmounted)
}
