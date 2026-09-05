use std::sync::mpsc;
use std::thread;

use serde::Serialize;
use tauri::{AppHandle, Emitter, Manager};

use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::network::runtime_flow;
use crate::state::client_state::ClientState;
use crate::workflow::backend_runtime;
use crate::workflow::network_runtime;
use crate::workflow::runtime_disk;

#[derive(Debug)]
struct RuntimeRescanWorkerUpdate {
    resolution: runtime_flow::NetworkRescanServerResolution,
}

struct RuntimeRescanReservationGuard {
    app: AppHandle,
    plans: Vec<runtime_flow::NetworkRescanServerPlan>,
}

impl RuntimeRescanReservationGuard {
    fn new(app: AppHandle, plans: Vec<runtime_flow::NetworkRescanServerPlan>) -> Self {
        Self { app, plans }
    }
}

impl Drop for RuntimeRescanReservationGuard {
    fn drop(&mut self) {
        if let Some(state) = self.app.try_state::<ClientState>() {
            runtime_flow::finish_network_rescan_plan_reservations(
                &state.network_client,
                &self.plans,
            );
            emit_runtime_disks_changed(&self.app);
        }
    }
}

pub const RUNTIME_DISKS_CHANGED_EVENT: &str = "network-runtime-changed";
pub const RUNTIME_RESCAN_STATE_CHANGED_EVENT: &str = "runtime-rescan-state-changed";
const RUNTIME_RESCAN_SETTLE_MAX_ROUNDS: usize = 3;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RuntimeRescanStateSnapshot {
    pub running: bool,
    pub last_completed_run_id: u64,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RuntimeRescanStartResult {
    pub run_id: u64,
    pub started: bool,
    pub running: bool,
}

#[derive(Debug, Clone, Copy, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum RuntimeRescanPhase {
    Started,
    Finished,
    Failed,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RuntimeRescanLifecycleEvent {
    pub run_id: u64,
    pub phase: RuntimeRescanPhase,
    pub error_text: Option<String>,
}

pub fn query_runtime_rescan_state(state: &ClientState) -> RuntimeRescanStateSnapshot {
    RuntimeRescanStateSnapshot {
        running: state.is_runtime_rescan_running(),
        last_completed_run_id: state.last_completed_runtime_rescan_run_id(),
    }
}

pub fn start_runtime_rescan(app: AppHandle) -> Result<RuntimeRescanStartResult, ApiError> {
    let Some(state) = app.try_state::<ClientState>() else {
        return Err(ApiError::new(
            "client-state-missing",
            "客户端状态不可用",
            None,
        ));
    };

    let (started, handle) = state.begin_or_join_runtime_rescan();

    if started {
        emit_runtime_rescan_state(&app, handle.run_id(), RuntimeRescanPhase::Started, None);

        let worker_app = app.clone();
        let worker_handle = handle.clone();
        thread::spawn(move || {
            let result = execute_runtime_rescan(&worker_app);
            finish_runtime_rescan(&worker_app, &worker_handle, result);
        });
    }

    Ok(RuntimeRescanStartResult {
        run_id: handle.run_id(),
        started,
        running: true,
    })
}

fn execute_runtime_rescan(app: &AppHandle) -> Result<(), ApiError> {
    let Some(state) = app.try_state::<ClientState>() else {
        return Err(ApiError::new(
            "client-state-missing",
            "客户端状态不可用",
            None,
        ));
    };

    let (plans, app_session_event) = {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        let mut app_session_event = settle_runtime_side_effects_in_place(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
        )
        .app_session_event;
        runtime_disk::rescan_local_runtime_disks(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
        );
        let settle_outcome = settle_runtime_side_effects_in_place(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
        );
        if app_session_event.is_none() {
            app_session_event = settle_outcome.app_session_event;
        }
        let plans = runtime_flow::collect_network_rescan_plans(
            disk_catalog.runtime_store(),
            &state.network_client,
        );
        persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())?;
        (plans, app_session_event)
    };
    emit_runtime_disks_changed(app);
    emit_app_session_runtime_event(app, app_session_event);

    let worker_app = app.clone();
    let spawn_cleanup_plans = plans.clone();
    thread::Builder::new()
        .name("yumedisk-runtime-rescan".to_string())
        .spawn(move || {
            let _reservation_guard =
                RuntimeRescanReservationGuard::new(worker_app.clone(), plans.clone());
            if let Err(error) = run_network_rescan_plans(&worker_app, plans) {
                eprintln!("network runtime rescan worker failed: {error:?}");
            }
        })
        .map_err(|error| {
            runtime_flow::finish_network_rescan_plan_reservations(
                &state.network_client,
                &spawn_cleanup_plans,
            );
            emit_runtime_disks_changed(app);
            ApiError::new(
                "runtime-rescan-worker-start-failed",
                "无法启动网络盘重扫任务",
                Some(error.to_string()),
            )
        })?;

    Ok(())
}

fn run_network_rescan_plans(
    app: &AppHandle,
    plans: Vec<runtime_flow::NetworkRescanServerPlan>,
) -> Result<(), ApiError> {
    let Some(state) = app.try_state::<ClientState>() else {
        return Err(ApiError::new(
            "client-state-missing",
            "客户端状态不可用",
            None,
        ));
    };
    let (update_sender, update_receiver) = mpsc::channel::<RuntimeRescanWorkerUpdate>();
    thread::scope(|scope| {
        for plan in plans {
            let sender = update_sender.clone();
            let network_client_mutex = &state.network_client;
            scope.spawn(move || {
                let resolution =
                    runtime_flow::resolve_network_rescan_plan(network_client_mutex, &plan);
                let _ = sender.send(RuntimeRescanWorkerUpdate { resolution });
            });
        }
        drop(update_sender);

        for worker_update in update_receiver {
            let app_session_event = {
                let mut disk_catalog = state
                    .disk_catalog
                    .lock()
                    .expect("disk catalog mutex should not be poisoned");
                runtime_flow::commit_runtime_rescan_resolution_runtime_only(
                    &state.backend,
                    disk_catalog.runtime_store_mut(),
                    &worker_update.resolution,
                );
                runtime_flow::finalize_network_rescan_resolution_sessions(
                    disk_catalog.runtime_store(),
                    &state.network_client,
                    worker_update.resolution,
                );
                let settle_outcome = settle_runtime_side_effects_in_place(
                    &state.backend,
                    disk_catalog.runtime_store_mut(),
                    &state.network_client,
                );
                if let Err(error) = persistence_service::save_client_state(
                    &state.backend,
                    disk_catalog.runtime_store_mut(),
                ) {
                    eprintln!("network runtime rescan state save failed: {error:?}");
                }
                settle_outcome.app_session_event
            };
            emit_runtime_disks_changed(app);
            emit_app_session_runtime_event(app, app_session_event);
        }

        Ok::<(), ApiError>(())
    })?;

    let final_app_session_event = finalize_runtime_rescan_side_effects(app)?;
    emit_app_session_runtime_event(app, final_app_session_event);

    Ok(())
}

fn finish_runtime_rescan(
    app: &AppHandle,
    handle: &crate::state::client_state::RuntimeRescanJoinHandle,
    result: Result<(), ApiError>,
) {
    let Some(state) = app.try_state::<ClientState>() else {
        return;
    };

    let phase = match &result {
        Ok(()) => RuntimeRescanPhase::Finished,
        Err(_) => RuntimeRescanPhase::Failed,
    };
    let error_text = result
        .as_ref()
        .err()
        .map(|error| resolve_api_error_text(error.clone()));
    state.finish_runtime_rescan(handle);

    emit_runtime_rescan_state(app, handle.run_id(), phase, error_text);
}

fn emit_runtime_disks_changed(app: &AppHandle) {
    let _ = app.emit(RUNTIME_DISKS_CHANGED_EVENT, ());
}

fn emit_app_session_runtime_event(
    app: &AppHandle,
    app_session_event: Option<backend_runtime::AppSessionRuntimeEvent>,
) {
    if let Some(payload) = app_session_event {
        let _ = app.emit(backend_runtime::APP_SESSION_RUNTIME_CHANGED_EVENT, payload);
    }
}

fn emit_runtime_rescan_state(
    app: &AppHandle,
    run_id: u64,
    phase: RuntimeRescanPhase,
    error_text: Option<String>,
) {
    let _ = app.emit(
        RUNTIME_RESCAN_STATE_CHANGED_EVENT,
        RuntimeRescanLifecycleEvent {
            run_id,
            phase,
            error_text,
        },
    );
}

fn resolve_api_error_text(error: ApiError) -> String {
    error.detail.unwrap_or(error.message)
}

#[derive(Debug, Default)]
struct RuntimeRescanSettleOutcome {
    app_session_event: Option<backend_runtime::AppSessionRuntimeEvent>,
    runtime_changed: bool,
}

fn settle_runtime_side_effects_in_place(
    backend: &backend_rust::BackendContext,
    runtime_store: &mut crate::state::disk_runtime::DiskRuntimeStore,
    network_client_mutex: &std::sync::Mutex<crate::state::network_client::NetworkClientState>,
) -> RuntimeRescanSettleOutcome {
    let mut outcome = RuntimeRescanSettleOutcome::default();

    for _ in 0..RUNTIME_RESCAN_SETTLE_MAX_ROUNDS {
        let backend_result = backend_runtime::sync_runtime_state(backend, runtime_store);
        if outcome.app_session_event.is_none() {
            outcome.app_session_event = backend_result.app_session_failed.map(|status_text| {
                backend_runtime::AppSessionRuntimeEvent {
                    phase: "failed".to_string(),
                    status_text,
                }
            });
        }

        let network_changed =
            network_runtime::sync_runtime_state(backend, runtime_store, network_client_mutex);
        let round_changed = backend_result.runtime_changed || network_changed;
        outcome.runtime_changed |= round_changed;
        if !round_changed {
            break;
        }
    }

    outcome
}

fn finalize_runtime_rescan_side_effects(
    app: &AppHandle,
) -> Result<Option<backend_runtime::AppSessionRuntimeEvent>, ApiError> {
    let Some(state) = app.try_state::<ClientState>() else {
        return Err(ApiError::new(
            "client-state-missing",
            "客户端状态不可用",
            None,
        ));
    };

    let settle_outcome = {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        let settle_outcome = settle_runtime_side_effects_in_place(
            &state.backend,
            disk_catalog.runtime_store_mut(),
            &state.network_client,
        );
        if settle_outcome.runtime_changed {
            persistence_service::save_client_state(
                &state.backend,
                disk_catalog.runtime_store_mut(),
            )?;
        }
        settle_outcome
    };

    if settle_outcome.runtime_changed {
        emit_runtime_disks_changed(app);
    }

    Ok(settle_outcome.app_session_event)
}
