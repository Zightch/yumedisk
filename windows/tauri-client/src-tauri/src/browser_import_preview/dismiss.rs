//! Dismissal and cleanup of a staged browser import preview.

use super::presentation::publish_preview_update;
use super::support::client_state_missing_error;
use super::support::map_dismiss_error;
use crate::api_error::ApiError;
use crate::network::handover;
use crate::state::browser_import_preview::BrowserImportPreviewCleanupPlan;
use crate::state::browser_import_preview::BrowserImportPreviewDismissOutcome;
use crate::state::browser_import_preview::BrowserImportPreviewStackSnapshot;
use crate::state::client_state::ClientState;
use network_core::DiskSession;
use network_core::LogicalSessionId;
use tauri::AppHandle;
use tauri::Manager;
pub fn dismiss_preview(
    app: &AppHandle,
    preview_id: u64,
) -> Result<BrowserImportPreviewStackSnapshot, ApiError> {
    let state = app
        .try_state::<ClientState>()
        .ok_or_else(client_state_missing_error)?;
    let BrowserImportPreviewDismissOutcome { update, cleanup } = {
        let mut preview_state = state
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        preview_state
            .dismiss_top(preview_id)
            .map_err(map_dismiss_error)?
    };

    cleanup_dismissed_preview(&state, cleanup);
    let snapshot = update.snapshot.clone();
    publish_preview_update(app, update);

    Ok(snapshot)
}

pub(super) fn cleanup_dismissed_preview(
    state: &ClientState,
    cleanup: BrowserImportPreviewCleanupPlan,
) {
    match cleanup {
        BrowserImportPreviewCleanupPlan::None => {}
        BrowserImportPreviewCleanupPlan::Session {
            logical_session_id,
            session,
        } => {
            cleanup_prepared_preview_session(state, logical_session_id, &session);
        }
    }
}

pub(super) fn cleanup_prepared_preview_session(
    _state: &ClientState,
    _logical_session_id: LogicalSessionId,
    session: &DiskSession,
) {
    handover::close_session_handles(std::slice::from_ref(session));
}
