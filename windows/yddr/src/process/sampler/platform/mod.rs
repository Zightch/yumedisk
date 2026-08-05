#[cfg(windows)]
mod windows;

#[cfg(windows)]
pub(super) fn capture_modules() -> super::model::ModuleEnumeration {
    windows::capture_modules()
}
#[cfg(windows)]
pub(super) fn capture_resources() -> super::model::ResourceCapture {
    windows::capture_resources()
}

#[cfg(not(windows))]
pub(super) fn capture_resources() -> super::super::model::ResourceCapture {
    super::super::model::ResourceCapture {
        sample: crate::ProcessResourceSample::default(),
        errors: vec![super::super::model::CaptureError::new(
            0,
            "process resource observation is Windows-only",
        )],
    }
}

#[cfg(not(windows))]
pub(super) fn capture_modules() -> super::super::model::ModuleEnumeration {
    super::super::model::ModuleEnumeration {
        modules: Vec::new(),
        truncated: false,
        errors: vec![super::super::model::CaptureError::new(
            0,
            "process module observation is Windows-only",
        )],
    }
}
