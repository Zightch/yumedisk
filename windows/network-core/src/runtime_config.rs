use std::sync::Arc;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NetworkRuntimeConfig {
    pub compression_enabled: bool,
}

impl Default for NetworkRuntimeConfig {
    fn default() -> Self {
        Self {
            compression_enabled: true,
        }
    }
}

#[derive(Clone, Debug)]
pub struct NetworkRuntimeConfigHandle {
    compression_enabled: Arc<AtomicBool>,
}

impl Default for NetworkRuntimeConfigHandle {
    fn default() -> Self {
        Self::new(NetworkRuntimeConfig::default())
    }
}

impl NetworkRuntimeConfigHandle {
    pub fn new(config: NetworkRuntimeConfig) -> Self {
        Self {
            compression_enabled: Arc::new(AtomicBool::new(config.compression_enabled)),
        }
    }

    pub fn snapshot(&self) -> NetworkRuntimeConfig {
        NetworkRuntimeConfig {
            compression_enabled: self.compression_enabled.load(Ordering::Acquire),
        }
    }

    pub fn set(&self, config: NetworkRuntimeConfig) {
        self.compression_enabled
            .store(config.compression_enabled, Ordering::Release);
    }
}

pub fn process_network_runtime_config() -> NetworkRuntimeConfig {
    process_network_runtime_config_handle().snapshot()
}

pub fn set_process_network_runtime_config(config: NetworkRuntimeConfig) {
    process_network_runtime_config_handle().set(config);
}

pub fn process_network_runtime_config_handle() -> NetworkRuntimeConfigHandle {
    PROCESS_NETWORK_RUNTIME_CONFIG
        .get_or_init(NetworkRuntimeConfigHandle::default)
        .clone()
}

static PROCESS_NETWORK_RUNTIME_CONFIG: OnceLock<NetworkRuntimeConfigHandle> = OnceLock::new();
