use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;

#[derive(Debug, Clone)]
pub struct AppSessionSnapshot {
    pub ready: bool,
    pub state_text: String,
}

pub fn restore_client_state(state: &ClientState) -> Result<(), ApiError> {
    state.backend.close();

    let restored_state = persistence_service::load_client_state(&state.img_host)?;
    state
        .backend
        .set_session_config(restored_state.session_config);

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    disk_catalog.replace_runtime_store(restored_state.disk_runtime_store);
    Ok(())
}

pub fn open_app_session(state: &ClientState) -> Result<AppSessionSnapshot, ApiError> {
    if let Err(error) = state.backend.open() {
        return Err(ApiError::new(
            "backend-session-open-failed",
            "打开 BackendRust session 失败",
            Some(format!(
                "open-failed({})",
                host_runtime::session::format_session_error(&error)
            )),
        ));
    }

    Ok(AppSessionSnapshot {
        ready: true,
        state_text: state.backend.session_state_text(),
    })
}
