use crate::CacheConfig;
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{TempFailureController, WaitRecorder};

#[derive(Debug, Clone)]
pub(crate) struct CacheDeps {
    temp: TempStore,
    #[cfg(any(test, feature = "test-hooks"))]
    hooks: crate::test_support::TestHooks,
    #[cfg(any(test, feature = "test-hooks"))]
    waits: WaitRecorder,
}

impl CacheDeps {
    pub(crate) fn new(config: &CacheConfig) -> Self {
        Self {
            temp: TempStore::new(config.temp_backend, config.temp_dir.clone()),
            #[cfg(any(test, feature = "test-hooks"))]
            hooks: crate::test_support::TestHooks::default(),
            #[cfg(any(test, feature = "test-hooks"))]
            waits: WaitRecorder::default(),
        }
    }

    pub(crate) fn temp(&self) -> &TempStore {
        &self.temp
    }

    pub(crate) fn temp_clone(&self) -> TempStore {
        self.temp.clone()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn with_test_hooks(mut self, hooks: crate::test_support::TestHooks) -> Self {
        self.hooks = hooks;
        self
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn with_temp_failures(mut self, failures: TempFailureController) -> Self {
        self.temp = self.temp.with_failures(failures);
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
}
