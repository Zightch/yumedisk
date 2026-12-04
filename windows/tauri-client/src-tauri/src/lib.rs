mod api_error;
mod backend;
mod browser_import_preview;
mod commands;
#[cfg(target_os = "windows")]
mod diagnostics;
mod host_paths;
mod network;
mod single_instance;
mod startup_args;
mod state;
mod workflow;

use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::thread;
use std::time::Duration;

use crate::backend::persistence_service;
use crate::commands::window;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::workflow::backend_runtime;
use crate::workflow::network_recovery;
use crate::workflow::network_runtime;
use tauri::image::Image;
use tauri::menu::{MenuBuilder, MenuEvent, MenuItem};
use tauri::tray::{MouseButton, MouseButtonState, TrayIconBuilder, TrayIconEvent};
use tauri::{AppHandle, Emitter, Manager, RunEvent, WindowEvent};

const MAIN_WINDOW_LABEL: &str = "main";
const TRAY_OPEN_ID: &str = "tray-open-main-window";
const TRAY_EXIT_ID: &str = "tray-exit-app";
const RUNTIME_EVENT_POLL_INTERVAL: Duration = Duration::from_millis(100);

fn show_main_window(app: &AppHandle) {
    let _ = window::request_or_show_main_window(app);
}

#[cfg(target_os = "windows")]
fn confirm_exit_while_syncing(app: &AppHandle) -> bool {
    use std::ffi::c_void;

    #[link(name = "user32")]
    unsafe extern "system" {
        fn MessageBoxW(
            hwnd: *mut c_void,
            text: *const u16,
            caption: *const u16,
            flags: u32,
        ) -> i32;
    }

    const MB_OKCANCEL: u32 = 0x0001;
    const MB_ICONWARNING: u32 = 0x0030;
    const MB_SETFOREGROUND: u32 = 0x0001_0000;
    const IDOK: i32 = 1;

    let Some(state) = app.try_state::<state::client_state::ClientState>() else {
        return true;
    };
    /* 退出确认必须覆盖所有可能丢数据的盘：后端还持有未刷新的 cache 或
       staged fragment，或者运行态仍在 Syncing。只数 Syncing 会漏掉缓存里
       有脏数据、但还没进入同步状态的盘。 */
    let unflushed = state
        .backend
        .snapshot_managed_disks()
        .iter()
        .filter(|snapshot| crate::backend::disk_service::has_unflushed_writes(snapshot))
        .count();
    let syncing = {
        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        disk_catalog
            .runtime_store()
            .snapshots()
            .into_iter()
            .filter(|snapshot| matches!(snapshot.status, DiskRuntimeStatus::Syncing))
            .count()
    };
    if unflushed == 0 && syncing == 0 {
        return true;
    }

    let text: Vec<u16> = format!(
        "还有 {} 个磁盘有未提交的写，{} 个磁盘正在同步。退出会丢弃尚未提交的数据。
仍要退出吗？",
        unflushed, syncing
    )
    .encode_utf16()
    .chain(std::iter::once(0))
    .collect();
    let caption: Vec<u16> = "YumeDisk".encode_utf16().chain(std::iter::once(0)).collect();
    let result = unsafe {
        MessageBoxW(
            std::ptr::null_mut(),
            text.as_ptr(),
            caption.as_ptr(),
            MB_OKCANCEL | MB_ICONWARNING | MB_SETFOREGROUND,
        )
    };
    result == IDOK
}

#[cfg(not(target_os = "windows"))]
fn confirm_exit_while_syncing(_app: &AppHandle) -> bool {
    true
}

fn build_tray(app: &AppHandle) -> tauri::Result<()> {
    let open_item = MenuItem::with_id(app, TRAY_OPEN_ID, "打开主窗口", true, None::<&str>)?;
    let exit_item = MenuItem::with_id(app, TRAY_EXIT_ID, "退出", true, None::<&str>)?;
    let menu = MenuBuilder::new(app)
        .item(&open_item)
        .item(&exit_item)
        .build()?;

    let tray_icon = app
        .default_window_icon()
        .cloned()
        .or_else(|| Image::from_path("icons/32x32.png").ok());

    let mut tray = TrayIconBuilder::with_id("main-tray")
        .menu(&menu)
        .show_menu_on_left_click(false)
        .tooltip("YumeDisk");

    if let Some(icon) = tray_icon {
        tray = tray.icon(icon);
    }

    tray.on_menu_event(|app, event: MenuEvent| match event.id().as_ref() {
        TRAY_OPEN_ID => show_main_window(app),
        TRAY_EXIT_ID => {
            if !confirm_exit_while_syncing(app) {
                return;
            }
            if let Some(state) = app.try_state::<state::client_state::ClientState>() {
                state.mark_exiting();
            }
            app.exit(0);
        }
        _ => {}
    })
    .on_tray_icon_event(|tray, event| {
        if let TrayIconEvent::DoubleClick {
            button: MouseButton::Left,
            ..
        }
        | TrayIconEvent::Click {
            button: MouseButton::Left,
            button_state: MouseButtonState::Up,
            ..
        } = event
        {
            show_main_window(&tray.app_handle());
        }
    })
    .build(app)?;

    Ok(())
}

fn spawn_runtime_event_watcher(app: AppHandle) {
    thread::spawn(move || {
        let mut previous_cache_busy_by_target = BTreeMap::new();
        let mut previous_reconnecting_disks = BTreeSet::new();
        loop {
            thread::sleep(RUNTIME_EVENT_POLL_INTERVAL);

            let Some(state) = app.try_state::<ClientState>() else {
                continue;
            };
            if state.is_exiting() {
                break;
            }
            let (changed, app_session_event) = {
                let mut disk_catalog = state
                    .disk_catalog
                    .lock()
                    .expect("disk catalog mutex should not be poisoned");
                let backend_result = backend_runtime::sync_runtime_state(
                    &state.backend,
                    disk_catalog.runtime_store_mut(),
                );
                let network_changed = network_runtime::sync_runtime_state(
                    &state.backend,
                    disk_catalog.runtime_store_mut(),
                    &state.network_client,
                );
                let syncing_changed = crate::workflow::runtime_disk::finalize_syncing_runtimes(
                    disk_catalog.runtime_store_mut(),
                );
                let changed =
                    backend_result.runtime_changed || network_changed || syncing_changed;
                if changed {
                    let _ = persistence_service::save_client_state(
                        &state.backend,
                        disk_catalog.runtime_store_mut(),
                    );
                }
                let app_session_event = backend_result.app_session_failed.map(|status_text| {
                    backend_runtime::AppSessionRuntimeEvent {
                        phase: "failed".to_string(),
                        status_text,
                    }
                });
                (changed, app_session_event)
            };
            let current_cache_busy_by_target = state
                .backend
                .snapshot_managed_disks()
                .into_iter()
                .map(|snapshot| {
                    (
                        snapshot.target_id,
                        crate::backend::disk_service::has_unflushed_writes(&snapshot),
                    )
                })
                .collect::<BTreeMap<_, _>>();
            let cache_busy_changed = current_cache_busy_by_target != previous_cache_busy_by_target;
            previous_cache_busy_by_target = current_cache_busy_by_target;
            let current_reconnecting_disks = {
                let network_client = state
                    .network_client
                    .lock()
                    .expect("network client mutex should not be poisoned");
                network_client.reconnecting_disk_keys()
            };
            let reconnecting_changed = current_reconnecting_disks != previous_reconnecting_disks;
            previous_reconnecting_disks = current_reconnecting_disks;

            if changed || cache_busy_changed || reconnecting_changed {
                let _ = app.emit(network_recovery::RUNTIME_DISKS_CHANGED_EVENT, ());
            }
            if let Some(app_session_event) = app_session_event {
                let _ = app.emit(
                    backend_runtime::APP_SESSION_RUNTIME_CHANGED_EVENT,
                    app_session_event,
                );
            }
        }
    });
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    let startup_args = match startup_args::parse_from_env(std::env::args_os()) {
        Ok(args) => args,
        Err(error) => {
            eprintln!("{}", error);
            return;
        }
    };
    let startup_protocol_uri = startup_args.protocol_uri().map(ToOwned::to_owned);

    let single_instance_guard = match single_instance::initialize(startup_args.protocol_uri()) {
        Ok(single_instance::StartupAction::Continue(guard)) => guard,
        Ok(single_instance::StartupAction::Exit) => return,
        Err(error) => {
            eprintln!("{}", error);
            return;
        }
    };

    #[cfg(target_os = "windows")]
    if let Err(error) = diagnostics::install() {
        eprintln!("{error}");
        return;
    }

    tauri::Builder::default()
        .manage(single_instance_guard)
        .manage(state::client_state::ClientState::default())
        .plugin(tauri_plugin_opener::init())
        .setup(move |app| {
            build_tray(app.handle())?;
            let single_instance_guard = app.state::<single_instance::SingleInstanceGuard>();
            single_instance::spawn_wake_listener(
                app.handle(),
                &single_instance_guard,
                show_main_window,
            );
            let protocol_app = app.handle().clone();
            single_instance::spawn_protocol_listener(move |protocol_uri| {
                browser_import_preview::handle_protocol_activation(
                    protocol_app.clone(),
                    protocol_uri,
                );
            })
            .map_err(std::io::Error::other)?;
            if let Some(protocol_uri) = startup_protocol_uri.clone() {
                browser_import_preview::handle_startup_action(app.handle(), &protocol_uri);
            }
            spawn_runtime_event_watcher(app.handle().clone());
            if let Some(state) = app.try_state::<state::client_state::ClientState>() {
                state.start_network_recovery_worker(app.handle().clone());
            }
            Ok(())
        })
        .on_window_event(|window, event| {
            if window.label() != MAIN_WINDOW_LABEL {
                return;
            }

            if let WindowEvent::CloseRequested { api, .. } = event {
                let Some(state) = window
                    .app_handle()
                    .try_state::<state::client_state::ClientState>()
                else {
                    return;
                };

                if state.is_exiting() {
                    return;
                }

                api.prevent_close();
                let _ = window.hide();
            }
        })
        .invoke_handler(tauri::generate_handler![
            commands::app_info::query_component_versions,
            commands::app_session::restore_client_state,
            commands::app_session::open_app_session,
            commands::app_session::notify_app_session_ready,
            commands::browser_import_preview::query_browser_import_preview_stack,
            commands::browser_import_preview::dismiss_browser_import_preview,
            commands::browser_import_preview::confirm_browser_import_preview,
            commands::window::notify_main_window_ready,
            commands::config::query_backend_defaults,
            commands::config::query_app_session_config,
            commands::config::load_client_theme,
            commands::config::save_client_theme,
            commands::diagnostics::query_diagnostic_status,
            commands::diagnostics::start_diagnostics,
            commands::diagnostics::stop_diagnostics,
            commands::disk::query_managed_disks,
            commands::disk::query_home_disk_list,
            commands::network_disk::retry_invalid_network_disks,
            commands::disk::create_memory_disk,
            commands::disk::pick_raw_file_path,
            commands::disk::pick_new_raw_file_path,
            commands::disk::create_file_disk,
            commands::disk::create_new_file_disk,
            commands::disk::mount_disk,
            commands::disk::eject_disk,
            commands::disk::stop_disk_sync,
            commands::disk::delete_disk,
            commands::disk::undo_delete_disk,
            commands::disk::commit_deleted_disk,
            commands::disk::update_disk,
            commands::network_disk::test_network_connection,
            commands::network_disk::create_network_draft,
            commands::network_disk::add_network_draft_item,
            commands::network_disk::remove_network_draft_item,
            commands::network_disk::submit_network_draft,
            commands::network_disk::dispose_network_draft
        ])
        .build(tauri::generate_context!())
        .expect("error while building tauri application")
        .run(|app, event| {
            if let RunEvent::Exit = event {
                if let Some(state) = app.try_state::<state::client_state::ClientState>() {
                    state.mark_exiting();
                    state.shutdown_network();
                }
                #[cfg(target_os = "windows")]
                if let Err(error) = diagnostics::shutdown() {
                    eprintln!("{error}");
                }
            }
        });
}
