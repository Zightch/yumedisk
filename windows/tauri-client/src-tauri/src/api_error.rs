use serde::Serialize;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ApiError {
    pub code: String,
    pub message: String,
    pub detail: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub image_state: Option<String>,
}

impl ApiError {
    pub fn new(
        code: impl Into<String>,
        message: impl Into<String>,
        detail: Option<String>,
    ) -> Self {
        Self {
            code: code.into(),
            message: message.into(),
            detail,
            image_state: None,
        }
    }

    pub fn with_image_state(mut self, image_state: &str) -> Self {
        self.image_state = Some(image_state.to_string());
        self
    }
}
