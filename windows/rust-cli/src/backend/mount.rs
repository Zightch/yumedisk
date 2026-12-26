use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::atomic::{AtomicBool, Ordering};

use network_core::DiskSession;
use network_core::LogicalSessionId;
use network_core::NetworkClientError;
use network_core::NetworkRuntime;
use network_core::NetworkRuntimeEvent;
use network_core::NetworkSessionRequest;
use network_core::SessionCloseReason;
use network_core::SessionLifecycleState;

use crate::diagnostics::NetworkMountDiagnosticSnapshot;

use super::types::AppResult;
use super::types::NetworkMountResult;

/// 已挂载网络盘。disk id / backend id / size / read_only 都从
/// `DiskSession::metadata()` 和 `remote_disk_id()` 实时读取，避免恢复后
/// backend id 变化时本地副本过期。
#[derive(Debug, Clone)]
pub(super) struct MountedNetworkDisk {
    pub(super) server_url: String,
    pub(super) session: DiskSession,
    pub(super) compact: Arc<compact::CompactSession>,
    pub(super) cache_enabled: bool,
    pub(super) reconnect_enabled: bool,
    cleanup_requested: Arc<AtomicBool>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct CompactUpdateOutcome {
    pub device_id: u32,
    pub compression_enabled: bool,
    pub compact_version: Option<u16>,
    pub refreshed: bool,
}

#[derive(Debug)]
pub(super) enum CompactUpdateError {
    NotMounted,
    Refresh {
        device_id: u32,
        error: NetworkClientError,
    },
}

#[derive(Clone)]
pub(super) struct NetworkMountRegistry {
    state: Arc<Mutex<NetworkMountState>>,
}

impl Default for NetworkMountRegistry {
    fn default() -> Self {
        let state = Arc::new(Mutex::new(NetworkMountState::default()));
        let weak_state = Arc::downgrade(&state);
        let network = {
            let state = state.lock().expect("network_mount_state poisoned");
            state.network.clone()
        };
        network.set_event_handler(move |event| {
            if let Some(state) = weak_state.upgrade() {
                NetworkMountRegistry { state }.handle_runtime_event(event);
            }
        });
        Self { state }
    }
}

#[derive(Default)]
struct NetworkMountState {
    network: NetworkRuntime,
    mounted: BTreeMap<u32, MountedNetworkDisk>,
    /* data-changed 通知可能先于 insert 到达（建盘成功到登记之间）。当前
    不变量是 logical session id == devid，所以直接按 devid 记录，
    insert 之前到达的通知在后续 peek 时仍然可见。 */
    pending_data_changed_device_ids: BTreeSet<u32>,
}

impl MountedNetworkDisk {
    pub(super) fn new(
        server_url: String,
        session: DiskSession,
        compact: Arc<compact::CompactSession>,
        cache_enabled: bool,
        reconnect_enabled: bool,
    ) -> Self {
        Self {
            server_url,
            session,
            compact,
            cache_enabled,
            reconnect_enabled,
            cleanup_requested: Arc::default(),
        }
    }

    // 回调只持有所属挂载实例的标志。devid 被复用后，旧介质不能标记新盘。
    pub(super) fn cleanup_marker(&self) -> Arc<dyn Fn() + Send + Sync> {
        let flag = Arc::clone(&self.cleanup_requested);
        Arc::new(move || flag.store(true, Ordering::Relaxed))
    }

    fn needs_cleanup(&self) -> bool {
        self.cleanup_requested.load(Ordering::Relaxed)
    }

    pub(super) fn shutdown(&self) {
        // 连接已断时先解除等待；可用会话保留到拆盘成功。
        let status = self.session.status();
        if status.lifecycle == SessionLifecycleState::Terminal || !status.connection_available {
            let _ = self.session.close();
        }
    }

    pub(super) fn mount_result(&self, device_id: u32) -> NetworkMountResult {
        let metadata = self.session.metadata();
        NetworkMountResult {
            device_id,
            server_url: self.server_url.clone(),
            disk_id: self.session.remote_disk_id().to_string(),
            session_id: self.session.session_id(),
            disk_size_bytes: metadata.disk_size_bytes,
            read_only: metadata.read_only,
            cache_enabled: self.cache_enabled,
            reconnect_enabled: self.reconnect_enabled,
        }
    }
}

impl NetworkMountRegistry {
    fn handle_runtime_event(&self, event: NetworkRuntimeEvent) {
        match event {
            NetworkRuntimeEvent::SessionTerminal {
                logical_session_id, ..
            } => {
                self.mark_session_for_cleanup(logical_session_id, false);
            }
            NetworkRuntimeEvent::SessionDataChanged { logical_session_id } => {
                self.mark_session_data_changed(logical_session_id);
            }
            NetworkRuntimeEvent::RemoteSessionClosed {
                logical_session_id,
                reason,
            } => {
                if reason != SessionCloseReason::NormalClose {
                    crate::diagnostics::record_remote_session_close(reason.code());
                }
                self.mark_session_for_cleanup(
                    logical_session_id,
                    matches!(
                        reason,
                        SessionCloseReason::RouteLost | SessionCloseReason::GatewayShutdown
                    ),
                );
            }
            NetworkRuntimeEvent::ConnectionDisconnected {
                endpoint,
                diagnostic,
                ..
            } => {
                crate::diagnostics::record_network_disconnect(diagnostic);
                self.mark_connection_for_cleanup(endpoint.as_str());
            }
        }
    }

    pub(super) fn insert(&self, device_id: u32, mounted: MountedNetworkDisk) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.mounted.insert(device_id, mounted);
    }

    pub(super) fn forget_failed_mount(&self, device_id: u32) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        if !state.mounted.contains_key(&device_id) {
            state.pending_data_changed_device_ids.remove(&device_id);
        }
    }

    pub(super) fn take(&self, device_id: u32) -> Option<MountedNetworkDisk> {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.pending_data_changed_device_ids.remove(&device_id);
        state.mounted.remove(&device_id)
    }

    fn mark_session_for_cleanup(
        &self,
        logical_session_id: LogicalSessionId,
        skip_reconnecting_route_lost: bool,
    ) {
        let Ok(device_id) = u32::try_from(logical_session_id.get()) else {
            return;
        };
        let state = self.state.lock().expect("network_mount_state poisoned");
        let Some(mounted) = state.mounted.get(&device_id) else {
            return;
        };
        if mounted.session.logical_session_id() != logical_session_id {
            return;
        }
        /* RouteLost / GatewayShutdown 且启用了自动重连时，network-core 会
        自己恢复 session；这时拔盘会丢掉 cache 和 staging，违反重连契约。
        只有固定会话或其它终态通知才把 devid 交给 reaper。 */
        if mounted.reconnect_enabled && skip_reconnecting_route_lost {
            return;
        }
        mounted.cleanup_requested.store(true, Ordering::Relaxed);
    }

    fn mark_connection_for_cleanup(&self, server_url: &str) {
        let state = self.state.lock().expect("network_mount_state poisoned");
        for mounted in state.mounted.values() {
            if mounted.server_url == server_url && !mounted.reconnect_enabled {
                mounted.cleanup_requested.store(true, Ordering::Relaxed);
            }
        }
    }

    pub(super) fn mark_session_data_changed(&self, logical_session_id: LogicalSessionId) {
        let Ok(device_id) = u32::try_from(logical_session_id.get()) else {
            return;
        };
        /* 只要收到 session 通知就先按 devid 记下来：devid 可能已经在挂载，
        也可能正在建盘、尚未 insert。通知被实际消费后再移除。 */
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .pending_data_changed_device_ids
            .insert(device_id);
    }

    pub(super) fn open_session(
        &self,
        request: NetworkSessionRequest,
    ) -> Result<DiskSession, NetworkClientError> {
        let network = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state.network.clone()
        };
        network.open_session(request)
    }

    pub(super) fn mounted(&self, id: u32) -> Option<MountedNetworkDisk> {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .get(&id)
            .cloned()
    }

    /// 查看当前仍处于挂载状态的待通知 devid，不消费任何状态。
    pub(super) fn peek_data_changed_device_ids(&self) -> Vec<u32> {
        let state = self.state.lock().expect("network_mount_state poisoned");
        state
            .pending_data_changed_device_ids
            .iter()
            .copied()
            .filter(|device_id| state.mounted.contains_key(device_id))
            .collect()
    }

    // 先领取再通知。回调期间同盘的新事件属于下一轮，不能被本次成功清掉。
    pub(super) fn notify_changes(
        &self,
        mut notify: impl FnMut(u32) -> AppResult<()>,
    ) -> AppResult<Vec<u32>> {
        let ids = self.peek_data_changed_device_ids();
        for &id in &ids {
            self.state
                .lock()
                .expect("network_mount_state poisoned")
                .pending_data_changed_device_ids
                .remove(&id);
            if let Err(error) = notify(id) {
                self.mark_session_data_changed(LogicalSessionId::new(u64::from(id)));
                return Err(format!(
                    "notify managed disk data changed devid={id} failed: {error}"
                ));
            }
        }
        Ok(ids)
    }

    pub(super) fn ensure_unique_mount(
        &self,
        server_url: &str,
        disk_id: &str,
        remote_backend_id: [u8; 16],
    ) -> AppResult<()> {
        let state = self.state.lock().expect("network_mount_state poisoned");
        for mounted in state.mounted.values() {
            if mounted.server_url != server_url {
                continue;
            }
            if mounted.session.remote_disk_id() == disk_id {
                return Err("duplicate remote disk".to_string());
            }
            if mounted.session.metadata().backend_id == remote_backend_id {
                return Err("duplicate remote backend".to_string());
            }
        }
        Ok(())
    }

    pub(super) fn cleanup_device_ids(&self) -> Vec<u32> {
        let state = self.state.lock().expect("network_mount_state poisoned");
        collect_cleanup_device_ids(&state.mounted)
    }

    pub(super) fn network_mounts(&self) -> Vec<NetworkMountResult> {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .iter()
            .map(|(device_id, mounted)| mounted.mount_result(*device_id))
            .collect()
    }

    pub(super) fn set_compact_compression(
        &self,
        device_id: u32,
        compression_enabled: bool,
    ) -> Result<CompactUpdateOutcome, CompactUpdateError> {
        let (session, compact) = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            let mounted = state
                .mounted
                .get(&device_id)
                .ok_or(CompactUpdateError::NotMounted)?;
            (mounted.session.clone(), Arc::clone(&mounted.compact))
        };
        let previous = compact.compression_enabled();
        match host_runtime::network::renegotiate_compact_profile(
            &session,
            &compact,
            compact.cache_enabled(),
            compression_enabled,
        ) {
            Ok(refreshed) => Ok(CompactUpdateOutcome {
                device_id,
                compression_enabled,
                compact_version: session.compact_version(),
                refreshed,
            }),
            Err(error) => {
                compact.set_compression_enabled(previous);
                Err(CompactUpdateError::Refresh { device_id, error })
            }
        }
    }

    pub(super) fn close_sessions(&self) {
        let sessions = self
            .state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .values()
            .map(|mounted| mounted.session.clone())
            .collect::<Vec<_>>();

        // Do not hold the registry lock while closing a session.  A close can
        // send a notice and trigger a connection callback that consults this
        // registry again.
        for session in sessions {
            let _ = session.close();
        }
    }

    pub(super) fn clear(&self) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let network = state.network.clone();
        state.mounted.clear();
        state.pending_data_changed_device_ids.clear();
        drop(state);
        network.close_all();
    }

    pub(super) fn try_diagnostic_snapshot(&self) -> Option<NetworkMountDiagnosticSnapshot> {
        let state = match self.state.try_lock() {
            Ok(state) => state,
            Err(TryLockError::WouldBlock) => return None,
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };
        let sessions = state
            .mounted
            .values()
            .map(|mounted| mounted.session.clone())
            .collect::<Vec<_>>();
        let connection_count = state.network.endpoint_count();
        let connected_connection_count = state.network.connection_count();
        let mut snapshot = NetworkMountDiagnosticSnapshot {
            connection_count: saturating_u32(connection_count),
            connected_connection_count: saturating_u32(connected_connection_count),
            mounted_disk_count: saturating_u32(state.mounted.len()),
            cached_disk_count: saturating_u32(
                state
                    .mounted
                    .values()
                    .filter(|mounted| mounted.cache_enabled)
                    .count(),
            ),
            terminal_session_count: 0,
            pending_cleanup_count: saturating_u32(
                state.mounted.values().filter(|m| m.needs_cleanup()).count(),
            ),
            pending_data_changed_count: saturating_u32(state.pending_data_changed_device_ids.len()),
        };
        drop(state);
        snapshot.terminal_session_count = saturating_u32(
            sessions
                .iter()
                .filter(|session| session.status().lifecycle == SessionLifecycleState::Terminal)
                .count(),
        );
        Some(snapshot)
    }
}

fn saturating_u32(value: usize) -> u32 {
    u32::try_from(value).unwrap_or(u32::MAX)
}

pub(super) fn collect_cleanup_device_ids(
    mounted_network_disks: &BTreeMap<u32, MountedNetworkDisk>,
) -> Vec<u32> {
    mounted_network_disks
        .iter()
        .filter_map(|(device_id, mounted)| {
            let status = mounted.session.status();
            if mounted.needs_cleanup()
                || status.lifecycle == SessionLifecycleState::Terminal
                || (!mounted.reconnect_enabled && !status.connection_available)
            {
                Some(*device_id)
            } else {
                None
            }
        })
        .collect()
}
