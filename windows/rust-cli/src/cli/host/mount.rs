use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;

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

#[derive(Debug, Clone)]
pub(super) struct MountedNetworkDisk {
    pub(super) server_url: String,
    pub(super) disk_id: String,
    pub(super) remote_backend_id: [u8; 16],
    pub(super) session: DiskSession,
    pub(super) compact: Arc<compact::CompactSession>,
    pub(super) disk_size_bytes: u64,
    pub(super) read_only: bool,
    pub(super) cache_enabled: bool,
    pub(super) reconnect_enabled: bool,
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
    pending_cleanup_device_ids: BTreeSet<u32>,
    pending_data_changed_device_ids: BTreeSet<u32>,
    /* data-changed 通知可能先于 insert 到达（建盘成功到登记之间）。先按
       logical session id 记下来，insert 时再补标对应 devid。 */
    pending_data_changed_sessions: BTreeSet<LogicalSessionId>,
}

impl MountedNetworkDisk {
    #[allow(clippy::too_many_arguments)]
    pub(super) fn new(
        server_url: String,
        disk_id: String,
        remote_backend_id: [u8; 16],
        session: DiskSession,
        compact: Arc<compact::CompactSession>,
        disk_size_bytes: u64,
        read_only: bool,
        cache_enabled: bool,
        reconnect_enabled: bool,
    ) -> Self {
        Self {
            server_url,
            disk_id,
            remote_backend_id,
            session,
            compact,
            disk_size_bytes,
            read_only,
            cache_enabled,
            reconnect_enabled,
        }
    }

    pub(super) fn shutdown(&self) {
        // Keep a usable session open until the media is dropped so its cache
        // and adopted records can flush. A terminal or dead session cannot
        // flush anything and must close first to unblock workers inside
        // AkRemoveDisk.
        let status = self.session.status();
        if status.lifecycle == SessionLifecycleState::Terminal || !status.connection_available {
            let _ = self.session.close();
        }
    }

    pub(super) fn mount_result(&self, device_id: u32) -> NetworkMountResult {
        NetworkMountResult {
            device_id,
            server_url: self.server_url.clone(),
            disk_id: self.disk_id.clone(),
            session_id: self.session.session_id(),
            disk_size_bytes: self.disk_size_bytes,
            read_only: self.read_only,
            cache_enabled: self.cache_enabled,
            reconnect_enabled: self.reconnect_enabled,
        }
    }
}

impl NetworkMountRegistry {
    fn handle_runtime_event(&self, event: NetworkRuntimeEvent) {
        match event {
            NetworkRuntimeEvent::SessionTerminal {
                logical_session_id,
                ..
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
                endpoint, diagnostic, ..
            } => {
                crate::diagnostics::record_network_disconnect(diagnostic);
                self.mark_connection_for_cleanup(endpoint.as_str());
            }
        }
    }

    pub(super) fn insert(&self, device_id: u32, mounted: MountedNetworkDisk) {
        let logical_session_id = mounted.session.logical_session_id();
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.mounted.insert(device_id, mounted);
        /* 通知比登记先到：把这条 devid 补进待通知集合。session 记录保留到
           通知被取走，同一 session 的后续 devid 也会一起补标。 */
        if state
            .pending_data_changed_sessions
            .contains(&logical_session_id)
        {
            state.pending_data_changed_device_ids.insert(device_id);
        }
    }

    pub(super) fn take(&self, device_id: u32) -> Option<MountedNetworkDisk> {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.pending_data_changed_device_ids.remove(&device_id);
        let removed = state.mounted.remove(&device_id);
        if let Some(mounted) = &removed {
            let logical_session_id = mounted.session.logical_session_id();
            let session_still_mounted = state
                .mounted
                .values()
                .any(|other| other.session.logical_session_id() == logical_session_id);
            if !session_still_mounted {
                state
                    .pending_data_changed_sessions
                    .remove(&logical_session_id);
            }
        }
        removed
    }

    pub(super) fn mark_for_cleanup(&self, device_id: u32) {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .pending_cleanup_device_ids
            .insert(device_id);
    }

    fn mark_session_for_cleanup(
        &self,
        logical_session_id: LogicalSessionId,
        skip_reconnecting_route_lost: bool,
    ) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let device_ids = state
            .mounted
            .iter()
            .filter_map(|(device_id, mounted)| {
                if mounted.session.logical_session_id() != logical_session_id {
                    return None;
                }
                /* RouteLost / GatewayShutdown 且启用了自动重连时，
                   network-core 会自己恢复 session；这时拔盘会丢掉 cache 和
                   staging，违反重连契约。只有固定会话或其它终态通知才把
                   devid 交给 reaper。 */
                if mounted.reconnect_enabled && skip_reconnecting_route_lost {
                    return None;
                }
                Some(*device_id)
            })
            .collect::<Vec<_>>();
        for device_id in device_ids {
            state.pending_cleanup_device_ids.insert(device_id);
        }
    }

    fn mark_connection_for_cleanup(&self, server_url: &str) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let device_ids = state
            .mounted
            .iter()
            .filter_map(|(device_id, mounted)| {
                if mounted.server_url == server_url && !mounted.reconnect_enabled {
                    Some(*device_id)
                } else {
                    None
                }
            })
            .collect::<Vec<_>>();
        for device_id in device_ids {
            state.pending_cleanup_device_ids.insert(device_id);
        }
    }

    pub(super) fn mark_session_data_changed(&self, logical_session_id: LogicalSessionId) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        /* 只要收到 session 通知就先记下来：同 session 可能已有 devid 挂载，
           同时还有 devid 在建盘、尚未 insert。先记 session，insert 时才能
           给后到的 devid 补标；通知被实际消费后再移除。 */
        state
            .pending_data_changed_sessions
            .insert(logical_session_id);
        let device_ids = state
            .mounted
            .iter()
            .filter_map(|(device_id, mounted)| {
                if mounted.session.logical_session_id() == logical_session_id {
                    Some(*device_id)
                } else {
                    None
                }
            })
            .collect::<Vec<_>>();
        for device_id in device_ids {
            state.pending_data_changed_device_ids.insert(device_id);
        }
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

    pub(super) fn clear_cleanup_mark(&self, device_id: u32) {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .pending_cleanup_device_ids
            .remove(&device_id);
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

    /// 某 devid 已经成功通知给驱动：只消费它自己的待通知记录，并在该
    /// session 的通知实际送达后移除 pending session。失败的目标不会调用
    /// 这里，因此下一轮仍能重试。
    pub(super) fn consume_data_changed_device(&self, device_id: u32) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.pending_data_changed_device_ids.remove(&device_id);
        if let Some(mounted) = state.mounted.get(&device_id) {
            let logical_session_id = mounted.session.logical_session_id();
            state
                .pending_data_changed_sessions
                .remove(&logical_session_id);
        }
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
            if mounted.disk_id == disk_id {
                return Err("duplicate remote disk".to_string());
            }
            if mounted.remote_backend_id == remote_backend_id {
                return Err("duplicate remote backend".to_string());
            }
        }
        Ok(())
    }

    pub(super) fn cleanup_marker(&self, device_id: u32) -> Arc<dyn Fn() + Send + Sync> {
        let registry = self.clone();
        Arc::new(move || {
            registry.mark_for_cleanup(device_id);
        })
    }

    pub(super) fn cleanup_device_ids(&self) -> Vec<u32> {
        let state = self.state.lock().expect("network_mount_state poisoned");
        collect_cleanup_device_ids(&state.mounted, &state.pending_cleanup_device_ids)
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

    pub(super) fn renegotiate_compact(
        &self,
        compression_enabled: bool,
    ) -> Result<usize, NetworkClientError> {
        let sessions = self
            .state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .values()
            .map(|mounted| (mounted.session.clone(), Arc::clone(&mounted.compact)))
            .collect::<Vec<_>>();
        let mut renegotiated = 0;
        for (session, compact) in sessions {
            compact.set_compression_enabled(compression_enabled);
            let target_version = *compact.advertised_versions().last().unwrap_or(&0);
            if session.compact_version() == Some(target_version) {
                continue;
            }
            session.refresh_compact()?;
            renegotiated += 1;
        }
        Ok(renegotiated)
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
        state.pending_cleanup_device_ids.clear();
        state.pending_data_changed_device_ids.clear();
        state.pending_data_changed_sessions.clear();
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
            pending_cleanup_count: saturating_u32(state.pending_cleanup_device_ids.len()),
            pending_data_changed_count: saturating_u32(state.pending_data_changed_device_ids.len()),
        };
        drop(state);
        snapshot.terminal_session_count = saturating_u32(
            sessions
                .iter()
                .filter(|session| {
                    session.status().lifecycle == SessionLifecycleState::Terminal
                })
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
    pending_cleanup_device_ids: &BTreeSet<u32>,
) -> Vec<u32> {
    mounted_network_disks
        .iter()
        .filter_map(|(device_id, mounted)| {
            let status = mounted.session.status();
            if pending_cleanup_device_ids.contains(device_id)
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

pub(super) fn close_session_for_cleanup(session: &DiskSession) -> bool {
    match session.close() {
        Ok(()) | Err(NetworkClientError::SessionUnavailable) => true,
        Err(_) => false,
    }
}

#[cfg(test)]
mod tests {
    use std::thread;
    use std::time::Duration;
    use std::time::Instant;

    use network_core::DiskSession;
    use network_core::LogicalSessionId;
    use network_core::ReconnectPolicy;
    use network_core::SessionLifecycleState;
    use network_core::test_support::MockGateway;
    use network_core::test_support::MockGatewayConfig;
    use network_core::test_support::TestCodec;
    use network_core::test_support::test_runtime;

    use super::MountedNetworkDisk;

    fn wait_for(mut predicate: impl FnMut() -> bool) {
        let deadline = Instant::now() + Duration::from_secs(3);
        while !predicate() {
            assert!(Instant::now() < deadline, "condition was not reached in time");
            thread::sleep(Duration::from_millis(5));
        }
    }

    fn open_test_session(gateway: &MockGateway, runtime: &network_core::NetworkRuntime, id: u64, reconnect: ReconnectPolicy) -> DiskSession {
        let mut request = gateway.open_request(
            LogicalSessionId::new(id),
            std::sync::Arc::new(TestCodec::new(vec![0])),
        );
        request.reconnect = reconnect;
        runtime.open_session(request).expect("session should open")
    }

    fn mounted(session: DiskSession) -> MountedNetworkDisk {
        MountedNetworkDisk::new(
            "zydn://127.0.0.1:9010".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            [0; 16],
            session,
            std::sync::Arc::new(compact::CompactSession::new(false, false)),
            4096,
            false,
            false,
            false,
        )
    }

    #[test]
    fn shutdown_keeps_a_usable_session_open_for_media_release() {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
                .expect("gateway should start");
        let runtime = test_runtime();
        let session = open_test_session(&gateway, &runtime, 31, ReconnectPolicy::Auto);
        let disk = mounted(session.clone());

        disk.shutdown();

        let status = session.status();
        assert_eq!(status.lifecycle, SessionLifecycleState::Ready);
        assert!(status.connection_available);
        session.close().expect("close should succeed");
        runtime.close_all();
    }

    #[test]
    fn shutdown_closes_a_dead_session_to_unblock_workers() {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
                .expect("gateway should start");
        let runtime = test_runtime();
        let session = open_test_session(&gateway, &runtime, 33, ReconnectPolicy::Disabled);
        gateway.drop_connections();
        wait_for(|| !session.status().connection_available);
        let disk = mounted(session.clone());

        disk.shutdown();

        assert!(matches!(
            session.status().lifecycle,
            SessionLifecycleState::Closed | SessionLifecycleState::Terminal
        ));
        runtime.close_all();
    }
}
