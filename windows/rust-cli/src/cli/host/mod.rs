use backend_rust::BackendContext;
use backend_rust::BackendStatsSnapshot;
use backend_rust::DebugSnapshot;
use backend_rust::ManagedDiskSnapshot;
use network_core::config::NetworkRuntimeConfig;

use crate::NetworkCacheDefaults;
use crate::cli::local::SharedMemoryRegistry;
use crate::diagnostics::SnapshotRegistrations;

mod disk;
mod media;
mod mount;
pub(in crate::cli) mod poll;
mod types;

pub use self::types::AppResult;
pub use self::types::CreateLocalDiskRequest;
pub use self::types::CreateLocalDiskSource;
pub use self::types::RemoveSharedMemorySelector;
pub use self::types::RemoveTargetSelector;

use self::media::mib_to_bytes;
use self::mount::NetworkMountRegistry;
use self::types::CreateSharedMemoryResult;

pub struct CliHost {
    context: BackendContext,
    shared_memory: SharedMemoryRegistry,
    network_mounts: NetworkMountRegistry,
    network_cache_defaults: NetworkCacheDefaults,
    network_runtime_config: NetworkRuntimeConfig,
    /* ack 丢失且 target 释放失败的盘：不再参与后续流程。 */
    disabled_targets: std::collections::BTreeSet<u32>,
    _diagnostic_registrations: SnapshotRegistrations,
}

impl CliHost {
    pub fn open() -> AppResult<Self> {
        let context = BackendContext::new();
        if !context.open() {
            let log_lines = context.snapshot_log_lines();
            for line in log_lines.iter().rev().take(24).rev() {
                eprintln!("[backend-log] {line}");
            }
            let error = log_lines
                .last()
                .cloned()
                .unwrap_or_else(|| "open-failed".to_string());
            return Err(error);
        }

        let network_mounts = NetworkMountRegistry::default();
        let diagnostic_mounts = network_mounts.clone();
        let diagnostic_registrations = crate::diagnostics::register_host_snapshot_providers(
            context.diagnostic_handle(),
            move || diagnostic_mounts.try_diagnostic_snapshot(),
        );

        Ok(Self {
            context,
            shared_memory: SharedMemoryRegistry::default(),
            network_mounts,
            network_cache_defaults: NetworkCacheDefaults::default(),
            network_runtime_config: NetworkRuntimeConfig::default(),
            disabled_targets: std::collections::BTreeSet::new(),
            _diagnostic_registrations: diagnostic_registrations,
        })
    }

    pub fn shutdown(&mut self) {
        self.network_mounts.close_sessions();
        self.remove_all_disks_for_shutdown();
        self.context.close();
        if std::env::var_os("YUMEDISK_DUMP_LOG").is_some() {
            for line in self
                .context
                .snapshot_log_lines()
                .iter()
                .rev()
                .take(24)
                .rev()
            {
                eprintln!("[backend-log] {line}");
            }
        }
        self.network_mounts.clear();
    }

    pub fn query_session_state_text(&self) -> String {
        self.context.query_session_state_text()
    }

    pub fn snapshot_managed_disks(&self) -> Vec<ManagedDiskSnapshot> {
        self.context.snapshot_managed_disks()
    }

    pub fn network_cache_defaults(&self) -> NetworkCacheDefaults {
        self.network_cache_defaults
    }

    pub fn set_network_cache_defaults(&mut self, defaults: NetworkCacheDefaults) {
        self.network_cache_defaults = defaults;
    }

    pub fn network_runtime_config(&self) -> NetworkRuntimeConfig {
        self.network_runtime_config
    }

    pub fn set_network_runtime_config(&mut self, config: NetworkRuntimeConfig) {
        self.network_runtime_config = config;
        self.network_mounts.set_runtime_config(config);
    }

    /// 压缩开关改动后，对已挂载会话逐个执行 pause → renegotiate → resume。
    pub fn renegotiate_network_compression(
        &self,
        compression_enabled: bool,
    ) -> Result<usize, network_core::client::NetworkClientError> {
        self.network_mounts.renegotiate_compact(compression_enabled)
    }

    pub fn query_backend_stats(&self) -> AppResult<BackendStatsSnapshot> {
        let mut stats = BackendStatsSnapshot::default();
        let mut error_text = String::new();
        if !self
            .context
            .query_backend_stats(&mut stats, Some(&mut error_text))
        {
            if error_text.is_empty() {
                error_text = "stats-query-failed".to_string();
            }
            return Err(error_text);
        }
        Ok(stats)
    }

    pub fn query_debug_snapshot(&self) -> AppResult<DebugSnapshot> {
        let mut snapshot = DebugSnapshot::default();
        let mut error_text = String::new();
        if !self
            .context
            .query_debug_snapshot(&mut snapshot, Some(&mut error_text))
        {
            if error_text.is_empty() {
                error_text = "debug-query-failed".to_string();
            }
            return Err(error_text);
        }
        Ok(snapshot)
    }

    pub fn create_shared_memory(&mut self, size_mib: u64) -> AppResult<CreateSharedMemoryResult> {
        let size_bytes = mib_to_bytes(size_mib)?;
        let smid = self.shared_memory.create_shared_memory(size_bytes)?;
        Ok(CreateSharedMemoryResult { smid, size_bytes })
    }
}

#[cfg(test)]
#[path = "../host_test.rs"]
mod tests;
