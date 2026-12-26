use std::sync::Arc;

use backend_rust::DiskSnapshot;
use backend_rust::SessionStats;

use crate::diagnostics::NetworkMountDiagnosticSnapshot;
use crate::diagnostics::SnapshotRegistrations;
use host_media::CacheConfig;

mod capture;
mod command_line;
mod disk;
mod media;
mod mount;
pub(crate) mod poll;
mod types;

pub use self::capture::CaptureStatus;
pub use self::capture::DiskCapture;
pub use self::capture::TracingMedia;
pub(crate) use self::command_line::tokenize_command_line;
#[cfg(test)]
pub(crate) use self::disk::remove_device_sequence;
pub(crate) use self::media::dense_memory_media;
pub use self::types::AppResult;
pub use self::types::CreateLocalDiskRequest;
pub use self::types::CreateLocalDiskSource;
pub use self::types::NetworkMountResult;
pub use self::types::RemoveDeviceSelector;
pub(crate) use host_runtime::session::SessionSlot;

pub(crate) use self::mount::CompactUpdateOutcome;
use self::mount::NetworkMountRegistry;

/// 后端会话的诊断注册：snapshot provider 与 AppKernel budget probe。
/// 调用方必须让它在 diagnostics shutdown 之后才释放。
pub(crate) struct BackendDiagnosticsRegistrations {
    _snapshot: SnapshotRegistrations,
    _budget_probe: yddr::BudgetProbeRegistration,
}

/// generic 的 CliHost 与 tests 的 SessionSlot 共用同一套后端诊断注册。
pub(crate) fn register_backend_diagnostics<F>(
    context: &Arc<SessionSlot>,
    mounts: F,
) -> BackendDiagnosticsRegistrations
where
    F: Fn() -> Option<NetworkMountDiagnosticSnapshot> + Send + Sync + 'static,
{
    let probe_context = Arc::downgrade(context);
    let budget_probe = crate::diagnostics::register_appkernel_budget_probe(move || {
        probe_context
            .upgrade()
            .and_then(|context| context.diagnostic_handle())
    });
    let diagnostic_context = Arc::downgrade(context);
    let snapshot = crate::diagnostics::register_host_snapshot_providers(
        move || {
            diagnostic_context
                .upgrade()
                .and_then(|context| context.diagnostic_handle())
        },
        mounts,
    );
    BackendDiagnosticsRegistrations {
        _snapshot: snapshot,
        _budget_probe: budget_probe,
    }
}

pub struct CliHost {
    context: Arc<SessionSlot>,
    network_mounts: NetworkMountRegistry,
    network_cache_defaults: std::sync::Mutex<CacheConfig>,
    disk_changes: std::sync::Mutex<()>,
    disk_capture: Arc<DiskCapture>,
    img_host: img_host::ImgHost,
    _diagnostic_registrations: BackendDiagnosticsRegistrations,
}

impl CliHost {
    pub fn open() -> AppResult<Self> {
        let context = Arc::new(SessionSlot::new());
        if let Err(error) = context.open() {
            return Err(format!("backend-session-open-failed: {error}"));
        }

        let network_mounts = NetworkMountRegistry::default();
        let diagnostic_mounts = network_mounts.clone();
        let diagnostic_registrations = register_backend_diagnostics(&context, move || {
            diagnostic_mounts.try_diagnostic_snapshot()
        });

        Ok(Self {
            context,
            network_mounts,
            network_cache_defaults: Default::default(),
            disk_changes: Default::default(),
            disk_capture: Arc::new(DiskCapture::default()),
            /* Bad plugin candidates are recorded by the registry; they do not
            block the CLI from starting with raw and other valid plugins. */
            img_host: img_host::ImgHost::load_from_exe_dir(),
            _diagnostic_registrations: diagnostic_registrations,
        })
    }

    pub fn shutdown(&self) {
        self.stop_disk_capture();
        /* 退出与 tauri 同口径：非安全删除，按 Discard 收口，不等待 cache 或
        flush，也不依赖网络会话。关会话与拆盘的先后不影响结果。 */
        self.network_mounts.close_sessions();
        let _ = self.remove_devices(RemoveDeviceSelector::All);
        if std::env::var_os("YUMEDISK_DUMP_LOG").is_some() {
            for line in self.context.log_lines().iter().rev().take(24).rev() {
                eprintln!("[backend-log] {line}");
            }
        }
        self.context.close();
        self.network_mounts.clear();
    }

    pub fn session_state_text(&self) -> String {
        self.context.session_state_text()
    }

    pub fn snapshot_managed_disks(&self) -> Vec<DiskSnapshot> {
        self.context.snapshot_disks()
    }

    pub fn network_cache_defaults(&self) -> CacheConfig {
        *self.network_cache_defaults.lock().expect("cache defaults")
    }

    pub fn img_host(&self) -> &img_host::ImgHost {
        &self.img_host
    }

    pub fn set_network_cache_defaults(&self, defaults: CacheConfig) {
        *self.network_cache_defaults.lock().expect("cache defaults") = defaults;
    }

    pub fn query_backend_stats(&self) -> AppResult<SessionStats> {
        self.context
            .stats()
            .ok_or_else(|| "session-not-open".to_string())
    }

    /// 只修改指定网络盘的运行时 compact 压缩开关，并按需刷新该会话。
    pub(crate) fn set_network_disk_compact(
        &self,
        device_id: u32,
        compression_enabled: bool,
    ) -> AppResult<CompactUpdateOutcome> {
        match self
            .network_mounts
            .set_compact_compression(device_id, compression_enabled)
        {
            Ok(outcome) => Ok(outcome),
            Err(mount::CompactUpdateError::NotMounted) => {
                let is_managed_disk = self
                    .snapshot_managed_disks()
                    .iter()
                    .any(|disk| disk.device_id == device_id);
                if is_managed_disk {
                    Err(format!("devid={device_id} is not a network disk"))
                } else {
                    Err(format!("unknown devid: {device_id}"))
                }
            }
            Err(mount::CompactUpdateError::Refresh { device_id, error }) => {
                Err(format!("compact refresh failed devid={device_id}: {error}"))
            }
        }
    }
}

#[cfg(test)]
mod tests;
