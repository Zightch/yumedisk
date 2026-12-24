use serde::Serialize;

use crate::api_error::ApiError;
use crate::backend::persistence_service;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ClientThemeDto {
    pub mode: String,
    pub color: String,
}

fn map_client_theme_dto(theme: crate::state::client_config::PersistedTheme) -> ClientThemeDto {
    ClientThemeDto {
        mode: theme.mode,
        color: theme.color,
    }
}

#[tauri::command]
pub fn load_client_theme() -> Result<Option<ClientThemeDto>, ApiError> {
    let theme = persistence_service::load_client_theme()?;
    Ok(theme.map(map_client_theme_dto))
}

#[tauri::command]
pub fn save_client_theme(mode: String, color: String) -> Result<(), ApiError> {
    persistence_service::save_client_theme(&mode, &color)
}
