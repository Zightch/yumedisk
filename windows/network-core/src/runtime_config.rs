use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NetworkConnectionConfig {
    pub require_tls: bool,
}

impl Default for NetworkConnectionConfig {
    fn default() -> Self {
        Self { require_tls: true }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NetworkRuntimeConfig {
    pub compression_enabled: bool,
}

impl Default for NetworkRuntimeConfig {
    fn default() -> Self {
        Self {
            compression_enabled: false,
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

#[cfg(test)]
mod tests {
    use super::NetworkConnectionConfig;

    #[test]
    fn connection_config_requires_tls_by_default() {
        assert!(NetworkConnectionConfig::default().require_tls);
    }
}
