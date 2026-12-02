#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{HeavyIoRecorder, WaitRecorder};

#[derive(Debug, Clone, Default)]
pub(crate) struct CacheDeps {
    #[cfg(any(test, feature = "test-hooks"))]
    hooks: crate::test_support::TestHooks,
    #[cfg(any(test, feature = "test-hooks"))]
    waits: WaitRecorder,
    #[cfg(any(test, feature = "test-hooks"))]
    heavy_io: HeavyIoRecorder,
}

impl CacheDeps {
    pub(crate) fn new() -> Self {
        Self::default()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn with_test_hooks(mut self, hooks: crate::test_support::TestHooks) -> Self {
        self.hooks = hooks;
        self
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn hooks(&self) -> &crate::test_support::TestHooks {
        &self.hooks
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn waits(&self) -> &WaitRecorder {
        &self.waits
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn heavy_io(&self) -> &HeavyIoRecorder {
        &self.heavy_io
    }
}
