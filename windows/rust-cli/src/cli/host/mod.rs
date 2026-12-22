use std::sync::Arc;

use backend_rust::DiskSnapshot;
use backend_rust::SessionSnapshot;
use backend_rust::SessionStats;
use network_core::config::NetworkRuntimeConfig;

use crate::diagnostics::SnapshotRegistrations;
use host_media::NetworkCacheDefaults;

mod capture;
mod disk;
mod media;
mod mount;
pub(in crate::cli) mod poll;
mod session;
mod types;

pub use self::capture::CaptureStatus;
pub use self::capture::DiskCapture;
pub use self::capture::TracingMedia;
pub use self::types::AppResult;
pub use self::types::CreateLocalDiskRequest;
pub use self::types::CreateLocalDiskSource;
pub use self::types::RemoveDeviceSelector;
pub(crate) use self::session::create_error_code;
pub(crate) use self::session::SessionSlot;

use self::mount::NetworkMountRegistry;

pub struct CliHost {
    context: Arc<SessionSlot>,
    network_mounts: NetworkMountRegistry,
    network_cache_defaults: NetworkCacheDefaults,
    network_runtime_config: NetworkRuntimeConfig,
    /* ack 丢失且 devid 释放失败的盘：不再参与后续流程。 */
    disabled_devices: std::collections::BTreeSet<u32>,
    disk_capture: std::sync::Arc<DiskCapture>,
    _diagnostic_registrations: SnapshotRegistrations,
}

impl CliHost {
    pub fn open() -> AppResult<Self> {
        let context = Arc::new(SessionSlot::new());
        let probe_context = Arc::downgrade(&context);
        let _appkernel_budget_probe = crate::diagnostics::register_appkernel_budget_probe(move || {
            probe_context
                .upgrade()
                .and_then(|context| context.diagnostic_handle())
        });
        if let Err(error) = context.open() {
            return Err(format!("backend-session-open-failed: {error}"));
        }

        let network_mounts = NetworkMountRegistry::default();
        let diagnostic_mounts = network_mounts.clone();
        let diagnostic_context = Arc::downgrade(&context);
        let diagnostic_registrations = crate::diagnostics::register_host_snapshot_providers(
            move || {
                diagnostic_context
                    .upgrade()
                    .and_then(|context| context.diagnostic_handle())
            },
            move || diagnostic_mounts.try_diagnostic_snapshot(),
        );

        Ok(Self {
            context,
            network_mounts,
            network_cache_defaults: NetworkCacheDefaults::default(),
            network_runtime_config: NetworkRuntimeConfig::default(),
            disabled_devices: std::collections::BTreeSet::new(),
            disk_capture: std::sync::Arc::new(DiskCapture::default()),
            _diagnostic_registrations: diagnostic_registrations,
        })
    }

    pub fn shutdown(&mut self) {
        self.stop_disk_capture();
        /* 退出与 tauri 同口径：非安全删除，按 Discard 收口，不等待 cache 或
           flush，也不依赖网络会话。关会话与拆盘的先后不影响结果。 */
        self.network_mounts.close_sessions();
        self.remove_all_disks_for_shutdown();
        self.context.close();
        if std::env::var_os("YUMEDISK_DUMP_LOG").is_some() {
            for line in self.context.log_lines().iter().rev().take(24).rev() {
                eprintln!("[backend-log] {line}");
            }
        }
        self.network_mounts.clear();
    }

    pub fn query_session_state_text(&self) -> String {
        self.context.session_state_text()
    }

    /// Shared session slot for test threads. The shell keeps the host mutex
    /// for normal commands; a test clones this Arc and uses the current
    /// session directly, so it never serializes behind (or holds) the host
    /// lock.
    pub(crate) fn session_slot(&self) -> Arc<SessionSlot> {
        Arc::clone(&self.context)
    }

    pub(crate) fn network_mount_count(&self) -> usize {
        self.network_mounts.network_mounts().len()
    }

    pub fn snapshot_managed_disks(&self) -> Vec<DiskSnapshot> {
        self.context.snapshot_disks()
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

    pub fn query_backend_stats(&self) -> AppResult<SessionStats> {
        self.context
            .stats()
            .ok_or_else(|| "session-not-open".to_string())
    }

    pub fn query_debug_snapshot(&self) -> AppResult<SessionSnapshot> {
        self.context
            .snapshot()
            .ok_or_else(|| "session-not-open".to_string())
    }
}

#[cfg(test)]
mod tests;
