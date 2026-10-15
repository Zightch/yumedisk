//! Preview stack presentation and stack-changed events.

use super::BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT;
use super::prepare::spawn_prepare_task;
use crate::state::browser_import_preview::BrowserImportPreviewPresentationUpdate;
use crate::state::browser_import_preview::BrowserImportPreviewStackSnapshot;
use crate::state::client_state::ClientState;
use tauri::AppHandle;
use tauri::Emitter;
use tauri::Manager;
pub fn emit_visible_preview_stack_if_needed(app: &AppHandle, state: &ClientState) {
    if !state.is_main_window_ready() || !state.is_app_session_ready() {
        return;
    }

    let update = {
        let mut preview_state = state
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        preview_state.sync_presentation()
    };
    if update.snapshot.entries.is_empty() {
        return;
    }
    publish_preview_update(app, update);
}

pub fn emit_browser_import_preview_stack_changed(
    app: &AppHandle,
    snapshot: &BrowserImportPreviewStackSnapshot,
) {
    let _ = app.emit(BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT, snapshot.clone());
}

pub(super) fn sync_preview_presentation_if_ready(
    app: &AppHandle,
) -> Option<BrowserImportPreviewPresentationUpdate> {
    let state = app.try_state::<ClientState>()?;
    if !state.is_main_window_ready() || !state.is_app_session_ready() {
        return None;
    }

    let mut preview_state = state
        .browser_import_preview
        .lock()
        .expect("browser import preview mutex should not be poisoned");
    Some(preview_state.sync_presentation())
}

pub(super) fn publish_preview_update(
    app: &AppHandle,
    update: BrowserImportPreviewPresentationUpdate,
) {
    emit_browser_import_preview_stack_changed(app, &update.snapshot);
    if let Some(task) = update.next_prepare_task {
        spawn_prepare_task(app.clone(), task);
    }
}
