use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;

use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::client::GatewayRuntime;
use network_core::client::LogicalSessionId;
use network_core::client::NetworkClientError;
use network_core::client::NetworkRuntime;
use network_core::client::NetworkSessionRequest;
use network_core::client::OpenedNetworkSession;
use network_core::client::SessionCloseNotice;
use network_core::client::SessionDataChangedNotice;
use network_core::config::NetworkRuntimeConfig;
#[cfg(test)]
use network_core::config::ServerUrl;
use network_core::protocol::SESSION_CLOSE_REASON_NORMAL_CLOSE;

use crate::diagnostics::NetworkMountDiagnosticSnapshot;

use super::types::AppResult;
use super::types::NetworkMountResult;

#[derive(Debug, Clone)]
pub(super) struct MountedNetworkDisk {
    pub(super) server_url: String,
    pub(super) disk_id: String,
    pub(super) remote_backend_id: [u8; 16],
    pub(super) session: DiskSession,
    pub(super) disk_size_bytes: u64,
    pub(super) read_only: bool,
    pub(super) cache_enabled: bool,
    pub(super) reconnect_enabled: bool,
}

#[derive(Debug, Default, Clone)]
pub(super) struct NetworkMountRegistry {
    state: Arc<Mutex<NetworkMountState>>,
}

#[derive(Debug, Default)]
struct NetworkMountState {
    network: NetworkRuntime,
    mounted: BTreeMap<u32, MountedNetworkDisk>,
    pending_cleanup_device_ids: BTreeSet<u32>,
    pending_data_changed_device_ids: BTreeSet<u32>,
    /* data-changed 通知可能先于 insert 到达（建盘成功到登记之间）。先按
       (server_url, session_id) 记下来，insert 时再补标对应 devid。 */
    pending_data_changed_sessions: BTreeSet<(String, u64)>,
}

impl MountedNetworkDisk {
    pub(super) fn new(
        server_url: String,
        disk_id: String,
        remote_backend_id: [u8; 16],
        session: DiskSession,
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
        if self.session.is_terminal() || !self.session.is_connection_alive() {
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
    pub(super) fn insert(&self, device_id: u32, mounted: MountedNetworkDisk) {
        let session_key = (mounted.server_url.clone(), mounted.session.session_id());
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.mounted.insert(device_id, mounted);
        /* 通知比登记先到：把这条 devid 补进待通知集合。session 记录保留到
           通知被取走，同一 session 的后续 devid 也会一起补标。 */
        if state.pending_data_changed_sessions.contains(&session_key) {
            state.pending_data_changed_device_ids.insert(device_id);
        }
    }

    pub(super) fn take(&self, device_id: u32) -> Option<MountedNetworkDisk> {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.pending_data_changed_device_ids.remove(&device_id);
        let removed = state.mounted.remove(&device_id);
        if let Some(mounted) = &removed {
            let session_key = (mounted.server_url.clone(), mounted.session.session_id());
            let session_still_mounted = state.mounted.values().any(|other| {
                other.server_url == session_key.0
                    && other.session.session_id() == session_key.1
            });
            if !session_still_mounted {
                state.pending_data_changed_sessions.remove(&session_key);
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

    pub(super) fn mark_session_for_cleanup(
        &self,
        server_url: &str,
        session_id: u64,
        reason_code: u16,
    ) {
        let device_ids = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state
                .mounted
                .iter()
                .filter_map(|(device_id, mounted)| {
                    if mounted.server_url != server_url
                        || mounted.session.session_id() != session_id
                    {
                        return None;
                    }
                    /* RouteLost 且启用了自动重连时，network-core 会自己恢复
                       session；这时拔盘会丢掉 cache 和 staging，违反重连契约。
                       只有终态关闭才把 devid 交给 reaper。 */
                    if mounted.reconnect_enabled
                        && reason_code
                            == network_core::protocol::SESSION_CLOSE_REASON_ROUTE_LOST
                    {
                        return None;
                    }
                    Some(*device_id)
                })
                .collect::<Vec<_>>()
        };

        let mut state = self.state.lock().expect("network_mount_state poisoned");
        for device_id in device_ids {
            state.pending_cleanup_device_ids.insert(device_id);
        }
    }

    pub(super) fn mark_connection_for_cleanup(&self, server_url: &str) {
        let device_ids = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state
                .mounted
                .iter()
                .filter_map(|(device_id, mounted)| {
                    if mounted.server_url == server_url && !mounted.reconnect_enabled {
                        Some(*device_id)
                    } else {
                        None
                    }
                })
                .collect::<Vec<_>>()
        };

        let mut state = self.state.lock().expect("network_mount_state poisoned");
        for device_id in device_ids {
            state.pending_cleanup_device_ids.insert(device_id);
        }
    }

    pub(super) fn mark_session_data_changed(&self, server_url: &str, session_id: u64) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        /* 只要收到 session 通知就先记下来：同 session 可能已有 devid 挂载，
           同时还有 devid 在建盘、尚未 insert。先记 session，insert 时才能
           给后到的 devid 补标；通知被实际消费后再移除。 */
        state
            .pending_data_changed_sessions
            .insert((server_url.to_string(), session_id));
        let device_ids = state
            .mounted
            .iter()
            .filter_map(|(device_id, mounted)| {
                if mounted.server_url == server_url && mounted.session.session_id() == session_id {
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
    ) -> Result<OpenedNetworkSession, NetworkClientError> {
        let network = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state.network.clone()
        };
        network.open_session_with_setup(request, |runtime| self.configure_runtime(runtime))
    }

    #[cfg(test)]
    pub(super) fn acquire_connection(
        &self,
        server_url: &ServerUrl,
    ) -> Result<Arc<GatewayConnection>, NetworkClientError> {
        let network = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state.network.clone()
        };
        network
            .acquire_with_setup(server_url, |runtime| self.configure_runtime(runtime))
            .map(|endpoint| endpoint.connection)
    }

    pub(super) fn unregister_matrix_session(&self, device_id: u32) {
        let network = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state.network.clone()
        };
        network.unregister_session(LogicalSessionId::new(u64::from(device_id)));
    }

    pub(super) fn configure_runtime(&self, runtime: &GatewayRuntime) {
        let notice_registry = self.clone();
        let notice_server_url = runtime.server_url().to_string();
        runtime.set_session_notice_handler(Some(Arc::new(move |notice: SessionCloseNotice| {
            if notice.reason_code != SESSION_CLOSE_REASON_NORMAL_CLOSE {
                crate::diagnostics::record_remote_session_close(notice.reason_code);
            }
            notice_registry.mark_session_for_cleanup(
                &notice_server_url,
                notice.session_id,
                notice.reason_code,
            );
        })));
        let data_changed_registry = self.clone();
        let data_changed_server_url = runtime.server_url().to_string();
        runtime.set_session_data_changed_handler(Some(Arc::new(
            move |notice: SessionDataChangedNotice| {
                data_changed_registry
                    .mark_session_data_changed(&data_changed_server_url, notice.session_id);
            },
        )));
        let disconnect_registry = self.clone();
        let disconnect_server_url = runtime.server_url().to_string();
        runtime.set_disconnect_handler(Some(Arc::new(move || {
            disconnect_registry.mark_connection_for_cleanup(&disconnect_server_url);
        })));
        runtime.set_disconnect_observer(Some(Arc::new(
            crate::diagnostics::record_network_disconnect,
        )));
    }

    pub(super) fn runtime(&self, server_url: &str) -> Option<GatewayRuntime> {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .network
            .runtime(server_url)
    }

    pub(super) fn release_connection_after_session_close(
        &self,
        connection: &Arc<GatewayConnection>,
    ) {
        let server_url = connection.server_url().as_str();
        if let Some(runtime) = self.runtime(server_url) {
            if let Some(current) = runtime.connection() {
                if current.should_close_after_session_close() {
                    let _ = current.close();
                }
            } else if !runtime.has_auto_reconnect_sessions() {
            }
            return;
        }
        if connection.should_close_after_session_close() {
            let _ = connection.close();
            return;
        }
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
            let session_key = (mounted.server_url.clone(), mounted.session.session_id());
            state.pending_data_changed_sessions.remove(&session_key);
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
            .map(|mounted| (mounted.session.clone(), mounted.cache_enabled))
            .collect::<Vec<_>>();
        let mut renegotiated = 0;
        for (session, cache_enabled) in sessions {
            let versions = if compression_enabled {
                network_core::client::compact_versions_for_cache(cache_enabled)
            } else {
                vec![network_core::client::VERSION_RAW]
            };
            session.renegotiate_compact(&versions)?;
            renegotiated += 1;
        }
        Ok(renegotiated)
    }

    pub(super) fn set_runtime_config(&self, config: NetworkRuntimeConfig) {
        let sessions = self
            .state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .values()
            .map(|mounted| mounted.session.clone())
            .collect::<Vec<_>>();
        for session in sessions {
            session.set_runtime_config(config);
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
        let (connection_count, connected_connection_count) = state.network.connection_counts();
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
                .filter(|session| session.try_diagnostic_snapshot().terminal)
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
            if pending_cleanup_device_ids.contains(device_id)
                || mounted.session.is_terminal()
                || (!mounted.reconnect_enabled && !mounted.session.is_connection_alive())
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
    use std::net::TcpListener;
    use std::thread;

    use network_core::client::DiskSession;
    use network_core::config::NetworkRuntimeConfigHandle;
    use network_core::test_support::clear_session;
    use network_core::test_support::expect_client_hello;
    use network_core::test_support::stage_connection;

    use super::MountedNetworkDisk;

    fn mounted(session: DiskSession) -> MountedNetworkDisk {
        MountedNetworkDisk::new(
            "zydn://127.0.0.1:9010".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            [0; 16],
            session,
            4096,
            false,
            false,
            false,
        )
    }

    #[test]
    fn shutdown_keeps_a_usable_session_open_for_media_release() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener
            .local_addr()
            .expect("listener address should exist");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("connection should be accepted");
            expect_client_hello(&mut stream);
            let mut byte = [0u8; 1];
            while std::io::Read::read(&mut stream, &mut byte).unwrap_or(0) > 0 {}
        });

        let connection = stage_connection(&format!("zydn://{address}"), 31);
        connection.connect().expect("connection should connect");
        let session = DiskSession::new(
            connection.clone(),
            31,
            NetworkRuntimeConfigHandle::default(),
        )
        .expect("session should build");
        let disk = mounted(session.clone());

        disk.shutdown();

        assert!(!session.is_closed());
        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn shutdown_closes_a_dead_session_to_unblock_workers() {
        let connection = stage_connection("zydn://127.0.0.1:9011", 33);
        let session = DiskSession::new(
            connection,
            33,
            NetworkRuntimeConfigHandle::default(),
        )
        .expect("session should build");
        clear_session(&session.connection(), 33);
        let disk = mounted(session.clone());

        disk.shutdown();

        assert!(session.is_closed() || session.is_terminal());
    }
}
