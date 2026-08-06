use tauri::AppHandle;

use crate::api_error::ApiError;
use crate::state::client_state::ClientState;
use crate::workflow::runtime_disk;
use crate::workflow::runtime_rescan;

use super::dto::EjectDiskRequestDto;
use super::dto::MountDiskRequestDto;
use super::dto::MountDiskResponse;
use super::dto::RuntimeRescanStartResponse;

pub(super) fn rescan_runtime_disks(app: AppHandle) -> Result<RuntimeRescanStartResponse, ApiError> {
    runtime_rescan::start_runtime_rescan(app).map(|result| RuntimeRescanStartResponse {
        run_id: result.run_id,
        started: result.started,
        running: result.running,
    })
}

pub(super) fn mount_disk(
    state: &ClientState,
    request: MountDiskRequestDto,
) -> Result<MountDiskResponse, ApiError> {
    let span = start_disk_operation(yddr_product::application_action::MOUNT_DISK);
    let result = (|| {
        runtime_rescan::ensure_runtime_rescan_idle(state)?;

        let target_id = {
            let mut disk_catalog = state
                .disk_catalog
                .lock()
                .expect("disk catalog mutex should not be poisoned");
            runtime_disk::mount_disk(
                &state.backend,
                disk_catalog.runtime_store_mut(),
                &state.network_client,
                &request.local_disk_id,
            )?
        };

        Ok(MountDiskResponse { target_id })
    })();
    finish_disk_operation(span, &result);
    result
}

pub(super) fn eject_disk(
    state: &ClientState,
    request: EjectDiskRequestDto,
) -> Result<(), ApiError> {
    let span = start_disk_operation(yddr_product::application_action::EJECT_DISK);
    let result = (|| {
        runtime_rescan::ensure_runtime_rescan_idle(state)?;

        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        runtime_disk::eject_disk(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
            &request.local_disk_id,
            request.allow_cache_busy,
        )
    })();
    finish_disk_operation(span, &result);
    result
}

fn start_disk_operation(action: u16) -> Option<yddr::ProductSpan> {
    yddr_product::start_operation(
        yddr::EventPriority::Normal,
        yddr::RuntimePoint::new(yddr::runtime_boundary::APPLICATION_REQUEST, action),
        None,
    )
}

fn finish_disk_operation<T>(span: Option<yddr::ProductSpan>, result: &Result<T, ApiError>) {
    yddr_product::finish_operation(span, i64::from(result.is_err()));
}
