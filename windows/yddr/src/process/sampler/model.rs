use std::path::PathBuf;

use crate::ProcessResourceSample;

#[derive(Debug)]
pub(super) struct ResourceCapture {
    pub sample: ProcessResourceSample,
    pub errors: Vec<CaptureError>,
}

#[derive(Debug, Clone)]
pub(super) struct ObservedModule {
    pub base_address: u64,
    pub image_size: u64,
    pub path: Option<PathBuf>,
    pub main_image: bool,
}

#[derive(Debug)]
pub(super) struct ModuleEnumeration {
    pub modules: Vec<ObservedModule>,
    pub truncated: bool,
    pub errors: Vec<CaptureError>,
}

#[derive(Debug, Clone)]
pub(super) struct CaptureError {
    pub system_error: u32,
    pub message: String,
}

impl CaptureError {
    pub(super) fn new(system_error: u32, message: impl Into<String>) -> Self {
        Self {
            system_error,
            message: message.into(),
        }
    }
}
