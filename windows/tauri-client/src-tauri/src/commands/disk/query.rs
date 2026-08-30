use crate::backend::disk_service;
use crate::state::client_state::ClientState;
use crate::workflow::runtime_disk;
use crate::workflow::runtime_rescan;

use super::dto::QueryHomeDiskListResponse;
use super::dto::QueryManagedDisksResponse;
use super::dto::RuntimeRescanStateResponse;
use super::mapper::build_home_disk_list_response;
use super::mapper::map_managed_disk_snapshot_dto;

pub(super) fn query_managed_disks(state: &ClientState) -> QueryManagedDisksResponse {
    let disks = disk_service::query_managed_disks(&state.backend)
        .into_iter()
        .map(map_managed_disk_snapshot_dto)
        .collect();

    QueryManagedDisksResponse { disks }
}

pub(super) fn query_home_disk_list(state: &ClientState) -> QueryHomeDiskListResponse {
    let snapshot = {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        if state.is_runtime_rescan_running() {
            runtime_disk::query_home_disk_list_without_sync(
                &state.backend,
                disk_catalog.runtime_store(),
                &state.network_client,
            )
        } else {
            runtime_disk::query_home_disk_list(
                &state.backend,
                disk_catalog.runtime_store_mut(),
                &state.network_client,
            )
        }
    };

    build_home_disk_list_response(snapshot)
}

pub(super) fn query_runtime_rescan_state(state: &ClientState) -> RuntimeRescanStateResponse {
    let snapshot = runtime_rescan::query_runtime_rescan_state(state);
    RuntimeRescanStateResponse {
        running: snapshot.running,
        last_completed_run_id: snapshot.last_completed_run_id,
    }
}
