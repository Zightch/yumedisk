use tauri::{AppHandle, Manager, State};

use crate::api_error::ApiError;
use crate::browser_import_preview;
use crate::state::client_state::ClientState;

const MAIN_WINDOW_LABEL: &str = "main";

fn reveal_main_window(app: &AppHandle) -> Result<(), ApiError> {
    let window = app.get_webview_window(MAIN_WINDOW_LABEL).ok_or_else(|| {
        ApiError::new(
            "main-window-not-found",
            "主窗口不存在",
            Some("找不到标记为 main 的主窗口".to_string()),
        )
    })?;

    window.show().map_err(|error| {
        ApiError::new(
            "show-main-window-failed",
            "显示主窗口失败",
            Some(error.to_string()),
        )
    })?;
    let _ = window.unminimize();
    let _ = window.set_focus();
    Ok(())
}

#[tauri::command]
pub fn notify_main_window_ready(
    app: AppHandle,
    state: State<'_, ClientState>,
) -> Result<(), ApiError> {
    state.mark_main_window_ready();
    if state.take_main_window_show_request() {
        reveal_main_window(&app)?;
    }
    browser_import_preview::emit_visible_preview_stack_if_needed(&app, &state);
    Ok(())
}

pub fn request_or_show_main_window(app: &AppHandle) -> Result<(), ApiError> {
    let Some(state) = app.try_state::<ClientState>() else {
        return reveal_main_window(app);
    };

    state.request_main_window_show();
    if state.is_main_window_ready() {
        let _ = state.take_main_window_show_request();
        reveal_main_window(app)?;
    }

    Ok(())
}
