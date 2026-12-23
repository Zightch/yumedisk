use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::sync::Arc;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use compact::CompactSession;
use host_media::CompactCodec;
use host_media::NetworkCacheDefaults;
use network_core::DiskSession;
use network_core::LogicalSessionId;
use network_core::NetworkRuntime;
use network_core::PayloadCodec;
use network_core::ReconnectPolicy;
use network_core::SessionCloseReason;
use network_core::SessionLifecycleState;
use network_core::test_support::MockGateway;
use network_core::test_support::MockGatewayConfig;
use network_core::test_support::TestCodec;
use network_core::test_support::test_runtime;

use super::CliHost;
use super::SessionSlot;
use super::capture::DiskCapture;
use super::mount::MountedNetworkDisk;
use super::mount::NetworkMountRegistry;
use super::mount::close_session_for_cleanup;
use super::mount::collect_cleanup_device_ids;
use super::types::NetworkMountResult;

struct ConnectedMountHarness {
    mounted: MountedNetworkDisk,
    gateway: MockGateway,
    runtime: NetworkRuntime,
}

impl ConnectedMountHarness {
    fn shutdown(self) {
        self.mounted.shutdown();
        let _ = self.mounted.session.close();
        self.runtime.close_all();
        drop(self.gateway);
    }
}

fn wait_for(mut predicate: impl FnMut() -> bool) {
    let deadline = Instant::now() + Duration::from_secs(5);
    while !predicate() {
        assert!(
            Instant::now() < deadline,
            "condition was not reached in time"
        );
        thread::sleep(Duration::from_millis(5));
    }
}

/// 测试里复现生产路径：先 peek，再对每个 devid 调用 consume。
fn drain_pending_data_changed(registry: &NetworkMountRegistry) -> Vec<u32> {
    let device_ids = registry.peek_data_changed_device_ids();
    for device_id in &device_ids {
        registry.consume_data_changed_device(*device_id);
    }
    device_ids
}

fn test_codec() -> Arc<dyn PayloadCodec> {
    Arc::new(TestCodec::new(vec![0]))
}

fn open_test_session(
    gateway: &MockGateway,
    runtime: &NetworkRuntime,
    logical_session_id: u64,
    reconnect: ReconnectPolicy,
    codec: Arc<dyn PayloadCodec>,
) -> DiskSession {
    let mut request = gateway.open_request(LogicalSessionId::new(logical_session_id), codec);
    request.reconnect = reconnect;
    runtime
        .open_session(request)
        .expect("session should open")
}

fn connected_mount_with_reconnect(
    _device_id: u32,
    disk_id: &str,
    logical_session_id: u64,
    reconnect_enabled: bool,
) -> ConnectedMountHarness {
    let gateway = MockGateway::start(MockGatewayConfig::new(disk_id, 4096, false))
        .expect("gateway should start");
    let runtime = test_runtime();
    let reconnect = if reconnect_enabled {
        ReconnectPolicy::Auto
    } else {
        ReconnectPolicy::Disabled
    };
    let session = open_test_session(
        &gateway,
        &runtime,
        logical_session_id,
        reconnect,
        test_codec(),
    );
    let server_url = gateway.server_url().as_str().to_string();
    let metadata = session.metadata();
    let mounted = MountedNetworkDisk::new(
        server_url,
        session.remote_disk_id().to_string(),
        metadata.backend_id,
        session,
        Arc::new(CompactSession::new(false, false)),
        4096,
        false,
        false,
        reconnect_enabled,
    );
    ConnectedMountHarness {
        mounted,
        gateway,
        runtime,
    }
}

fn connected_mount(
    device_id: u32,
    disk_id: &str,
    logical_session_id: u64,
) -> ConnectedMountHarness {
    connected_mount_with_reconnect(device_id, disk_id, logical_session_id, false)
}

fn mount_sharing_session(
    source: &MountedNetworkDisk,
    disk_id: &str,
    remote_backend_id: [u8; 16],
) -> MountedNetworkDisk {
    MountedNetworkDisk::new(
        source.server_url.clone(),
        disk_id.to_string(),
        remote_backend_id,
        source.session.clone(),
        Arc::clone(&source.compact),
        source.disk_size_bytes,
        source.read_only,
        source.cache_enabled,
        source.reconnect_enabled,
    )
}

fn mounted_from_registry_session(
    gateway: &MockGateway,
    session: &DiskSession,
    compact: Arc<CompactSession>,
    cache_enabled: bool,
    reconnect_enabled: bool,
) -> MountedNetworkDisk {
    let metadata = session.metadata();
    MountedNetworkDisk::new(
        gateway.server_url().as_str().to_string(),
        session.remote_disk_id().to_string(),
        metadata.backend_id,
        session.clone(),
        compact,
        metadata.disk_size_bytes,
        metadata.read_only,
        cache_enabled,
        reconnect_enabled,
    )
}

fn open_registry_session(
    registry: &NetworkMountRegistry,
    gateway: &MockGateway,
    logical_session_id: u64,
    reconnect: ReconnectPolicy,
    codec: Arc<dyn PayloadCodec>,
) -> DiskSession {
    let mut request = gateway.open_request(LogicalSessionId::new(logical_session_id), codec);
    request.reconnect = reconnect;
    registry
        .open_session(request)
        .expect("session should open on registry runtime")
}

#[test]
fn collect_cleanup_device_ids_includes_explicit_pending_devids() {
    let mount = connected_mount(3, "A1b2C3d4E5f6G7h8", 77);
    let mounted_network_disks = BTreeMap::from([(3, mount.mounted.clone())]);
    let pending_cleanup_device_ids = BTreeSet::from([3]);

    assert_eq!(
        collect_cleanup_device_ids(&mounted_network_disks, &pending_cleanup_device_ids),
        vec![3]
    );

    mount.shutdown();
}

#[test]
fn collect_cleanup_device_ids_includes_connection_loss() {
    let mount = connected_mount_with_reconnect(4, "A1b2C3d4E5f6G7h8", 77, false);
    mount.gateway.drop_connections();
    wait_for(|| !mount.mounted.session.status().connection_available);
    let mounted_network_disks = BTreeMap::from([(4, mount.mounted.clone())]);

    assert_eq!(
        collect_cleanup_device_ids(&mounted_network_disks, &BTreeSet::new()),
        vec![4]
    );

    mount.shutdown();
}

#[test]
fn collect_cleanup_device_ids_keeps_reconnecting_sessions_during_connection_loss() {
    let mount = connected_mount_with_reconnect(4, "A1b2C3d4E5f6G7h8", 77, true);
    mount.gateway.set_reject_next_opens(1000);
    mount.gateway.drop_connections();
    wait_for(|| mount.mounted.session.status().reconnecting);
    let mounted_network_disks = BTreeMap::from([(4, mount.mounted.clone())]);

    assert!(
        collect_cleanup_device_ids(&mounted_network_disks, &BTreeSet::new()).is_empty()
    );

    mount.shutdown();
}

#[test]
fn collect_cleanup_device_ids_includes_terminal_sessions() {
    let mount = connected_mount(5, "A1b2C3d4E5f6G7h8", 88);
    let wire_session_id = mount
        .gateway
        .last_wire_session_id()
        .expect("opened session should have a wire id");
    mount
        .gateway
        .send_close_notice(wire_session_id, SessionCloseReason::UpstreamSessionClosed);
    wait_for(|| {
        mount.mounted.session.status().lifecycle == SessionLifecycleState::Terminal
    });
    let mounted_network_disks = BTreeMap::from([(5, mount.mounted.clone())]);

    assert_eq!(
        collect_cleanup_device_ids(&mounted_network_disks, &BTreeSet::new()),
        vec![5]
    );

    mount.shutdown();
}

#[test]
fn network_mount_registry_renegotiates_compression_on_live_sessions() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let compact = Arc::new(CompactSession::new(false, false));
    let codec = Arc::new(CompactCodec::new(Arc::clone(&compact)));
    let session = open_registry_session(
        &registry,
        &gateway,
        102,
        ReconnectPolicy::Auto,
        codec,
    );
    assert_eq!(session.compact_version(), Some(0));
    let mounted = mounted_from_registry_session(
        &gateway,
        &session,
        Arc::clone(&compact),
        false,
        false,
    );
    registry.insert(9, mounted);

    assert_eq!(registry.renegotiate_compact(true).expect("refresh"), 1);
    assert_eq!(compact.advertised_versions(), vec![0, 1, 2]);
    assert_eq!(session.compact_version(), Some(2));

    assert_eq!(
        registry.renegotiate_compact(true).expect("same version"),
        0
    );
    assert_eq!(session.compact_version(), Some(2));

    assert_eq!(registry.renegotiate_compact(false).expect("disable"), 1);
    assert_eq!(compact.advertised_versions(), vec![0]);
    assert_eq!(session.compact_version(), Some(0));

    session.close().expect("close should succeed");
    registry.clear();
}

#[test]
fn network_mount_registry_tracks_mounts_and_cleanup_marks() {
    let mount = connected_mount(6, "A1b2C3d4E5f6G7h8", 99);
    let registry = NetworkMountRegistry::default();
    registry.insert(6, mount.mounted.clone());

    assert_eq!(
        registry.network_mounts(),
        vec![NetworkMountResult {
            device_id: 6,
            server_url: mount.mounted.server_url.clone(),
            disk_id: mount.mounted.disk_id.clone(),
            session_id: 99,
            disk_size_bytes: 4096,
            read_only: false,
            cache_enabled: false,
            reconnect_enabled: false,
        }]
    );

    registry.mark_for_cleanup(6);
    assert_eq!(registry.cleanup_device_ids(), vec![6]);

    let taken = registry.take(6).expect("mount should exist");
    assert_eq!(taken.session.session_id(), 99);
    registry.clear_cleanup_mark(6);
    assert!(registry.network_mounts().is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_reuses_one_runtime_connection() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let first = open_registry_session(
        &registry,
        &gateway,
        1,
        ReconnectPolicy::Auto,
        test_codec(),
    );
    let second = open_registry_session(
        &registry,
        &gateway,
        2,
        ReconnectPolicy::Auto,
        test_codec(),
    );
    let snapshot = registry
        .try_diagnostic_snapshot()
        .expect("snapshot should be available");
    assert_eq!(snapshot.connection_count, 1);
    assert_eq!(snapshot.connected_connection_count, 1);

    first.close().expect("first close");
    second.close().expect("second close");
    registry.clear();
}

#[test]
fn network_mount_registry_rejects_duplicate_remote_disk_and_backend() {
    let mount = connected_mount(7, "A1b2C3d4E5f6G7h8", 100);
    let registry = NetworkMountRegistry::default();
    registry.insert(7, mount.mounted.clone());

    let duplicate_disk = registry
        .ensure_unique_mount(&mount.mounted.server_url, &mount.mounted.disk_id, [1u8; 16])
        .expect_err("duplicate disk should fail");
    assert_eq!(duplicate_disk, "duplicate remote disk");

    let duplicate_backend = registry
        .ensure_unique_mount(
            &mount.mounted.server_url,
            "B1b2C3d4E5f6G7h8",
            mount.mounted.remote_backend_id,
        )
        .expect_err("duplicate backend should fail");
    assert_eq!(duplicate_backend, "duplicate remote backend");

    let other_server =
        registry.ensure_unique_mount("zydn://127.0.0.1:2", &mount.mounted.disk_id, [0u8; 16]);
    assert!(other_server.is_ok());

    mount.shutdown();
}

#[test]
fn network_mount_registry_tracks_pending_data_changed_device_ids() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let registry = NetworkMountRegistry::default();
    registry.insert(8, mount.mounted.clone());

    registry.mark_session_data_changed(LogicalSessionId::new(101));
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_keeps_data_changed_notice_that_arrives_before_insert() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let registry = NetworkMountRegistry::default();

    /* 建盘成功但还没 insert：通知先到，devid 还不存在。 */
    registry.mark_session_data_changed(LogicalSessionId::new(101));

    /* insert 时按 session 补标 devid，通知不能丢。 */
    registry.insert(8, mount.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);

    /* 通知取走后，同 session 的新 devid 不再收到这次通知。 */
    let late = mount_sharing_session(&mount.mounted, "B1b2C3d4E5f6G7h8", [1u8; 16]);
    registry.insert(9, late);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_marks_every_devid_of_a_pending_session() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let second = mount_sharing_session(&mount.mounted, "B1b2C3d4E5f6G7h8", [1u8; 16]);
    let registry = NetworkMountRegistry::default();

    /* 同一 session 的 data-changed 通知先于两个 devid 的登记。 */
    registry.mark_session_data_changed(LogicalSessionId::new(101));
    registry.insert(8, mount.mounted.clone());
    registry.insert(9, second);

    let mut device_ids = drain_pending_data_changed(&registry);
    device_ids.sort_unstable();
    assert_eq!(device_ids, vec![8, 9]);

    mount.shutdown();
}

#[test]
fn network_mount_registry_keeps_unrelated_pending_session_when_consuming_devids() {
    let pending = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let ready = connected_mount(9, "B1b2C3d4E5f6G7h8", 102);
    let registry = NetworkMountRegistry::default();

    /* session A 的通知先到，但 A 还没 insert；session B 已挂载并被标记。 */
    registry.mark_session_data_changed(LogicalSessionId::new(101));
    registry.insert(9, ready.mounted.clone());
    registry.mark_session_data_changed(LogicalSessionId::new(102));

    /* 取 B 的通知不能把 A 的待处理 session 一起清掉。 */
    assert_eq!(drain_pending_data_changed(&registry), vec![9]);

    registry.insert(8, pending.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);

    pending.shutdown();
    ready.shutdown();
}

#[test]
fn network_mount_registry_does_not_replay_consumed_notice_to_late_devid() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let registry = NetworkMountRegistry::default();

    registry.mark_session_data_changed(LogicalSessionId::new(101));
    registry.insert(8, mount.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);

    /* 通知已经被 devid 8 消费；之后同 session 的新 devid 不再收到旧通知。 */
    let late = mount_sharing_session(&mount.mounted, "B1b2C3d4E5f6G7h8", [1u8; 16]);
    registry.insert(9, late);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_marks_late_devid_when_session_peer_is_already_mounted() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let late = mount_sharing_session(&mount.mounted, "B1b2C3d4E5f6G7h8", [1u8; 16]);
    let registry = NetworkMountRegistry::default();
    registry.insert(8, mount.mounted.clone());

    /* A 已挂载、B 还没 insert 时收到 session 通知。 */
    registry.mark_session_data_changed(LogicalSessionId::new(101));

    registry.insert(9, late);
    let mut device_ids = drain_pending_data_changed(&registry);
    device_ids.sort_unstable();
    assert_eq!(device_ids, vec![8, 9]);

    mount.shutdown();
}

#[test]
fn network_data_changed_notify_failure_keeps_failed_and_remaining_devids_pending() {
    let first = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let second = connected_mount(9, "B1b2C3d4E5f6G7h8", 102);
    let registry = NetworkMountRegistry::default();
    registry.insert(8, first.mounted.clone());
    registry.insert(9, second.mounted.clone());
    registry.mark_session_data_changed(LogicalSessionId::new(101));
    registry.mark_session_data_changed(LogicalSessionId::new(102));

    let mut host = CliHost {
        context: Arc::new(SessionSlot::new()),
        network_mounts: registry,
        network_cache_defaults: NetworkCacheDefaults::default(),
        compression_enabled: false,
        disabled_devices: BTreeSet::new(),
        disk_capture: Arc::new(DiskCapture::default()),
        _diagnostic_registrations: crate::diagnostics::SnapshotRegistrations::default(),
    };

    /* 第一个 devid 通知失败：调用返回错误，剩余 devid 不能被提前消费。 */
    let mut attempts = Vec::new();
    let error = host
        .apply_network_data_changed_with(|_host, device_id, error_text| {
            attempts.push(device_id);
            *error_text = "notify-failed".to_string();
            false
        })
        .expect_err("first notification should fail");
    assert_eq!(attempts, vec![8]);
    assert!(error.contains("devid=8"));
    assert_eq!(host.network_mounts.peek_data_changed_device_ids(), vec![8, 9]);

    /* 下一轮重试：失败的和未处理的 devid 都能被成功处理。 */
    let mut notified = Vec::new();
    let changed = host
        .apply_network_data_changed_with(|_host, device_id, _error_text| {
            notified.push(device_id);
            true
        })
        .expect("retry should succeed");
    assert_eq!(notified, vec![8, 9]);
    assert_eq!(changed, vec![8, 9]);
    assert!(host.network_mounts.peek_data_changed_device_ids().is_empty());

    first.shutdown();
    second.shutdown();
}

#[test]
fn network_mount_registry_closes_sessions_before_backend_shutdown() {
    let mount = connected_mount(11, "A1b2C3d4E5f6G7h8", 123);
    let wire_session_id = mount
        .gateway
        .last_wire_session_id()
        .expect("opened session should have a wire id");
    let registry = NetworkMountRegistry::default();
    registry.insert(11, mount.mounted.clone());

    registry.close_sessions();

    assert_eq!(
        mount.mounted.session.status().lifecycle,
        SessionLifecycleState::Closed
    );
    wait_for(|| {
        mount
            .gateway
            .close_notice_reasons()
            .contains(&(wire_session_id, SessionCloseReason::NormalClose.code()))
    });

    registry.clear();
    mount.shutdown();
}

#[test]
fn network_mount_registry_reclaims_endpoint_after_last_session_close() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session = open_registry_session(
        &registry,
        &gateway,
        122,
        ReconnectPolicy::Disabled,
        test_codec(),
    );
    let snapshot = registry
        .try_diagnostic_snapshot()
        .expect("snapshot should be available");
    assert_eq!(snapshot.connection_count, 1);
    assert_eq!(snapshot.connected_connection_count, 1);

    session.close().expect("close should succeed");

    let snapshot = registry
        .try_diagnostic_snapshot()
        .expect("snapshot should be available");
    assert_eq!(snapshot.connection_count, 0);
    assert_eq!(snapshot.connected_connection_count, 0);

    registry.clear();
}

#[test]
fn close_session_for_cleanup_marks_session_as_closed() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let runtime = test_runtime();
    let session = open_test_session(
        &gateway,
        &runtime,
        123,
        ReconnectPolicy::Disabled,
        test_codec(),
    );

    assert!(close_session_for_cleanup(&session));
    assert_eq!(
        session.status().lifecycle,
        SessionLifecycleState::Closed
    );
    runtime.close_all();
}

#[test]
fn network_mount_registry_event_marks_data_changed_devid() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session = open_registry_session(
        &registry,
        &gateway,
        201,
        ReconnectPolicy::Disabled,
        test_codec(),
    );
    let wire_session_id = gateway
        .last_wire_session_id()
        .expect("opened session should have a wire id");
    let mounted = mounted_from_registry_session(
        &gateway,
        &session,
        Arc::new(CompactSession::new(false, false)),
        false,
        false,
    );
    registry.insert(12, mounted);

    gateway.send_data_changed_notice(wire_session_id);
    wait_for(|| registry.peek_data_changed_device_ids() == vec![12]);
    assert_eq!(drain_pending_data_changed(&registry), vec![12]);

    session.close().expect("close should succeed");
    registry.clear();
}

#[test]
fn network_mount_registry_event_keeps_route_lost_reconnect_session() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session = open_registry_session(
        &registry,
        &gateway,
        202,
        ReconnectPolicy::Auto,
        test_codec(),
    );
    let wire_session_id = gateway
        .last_wire_session_id()
        .expect("opened session should have a wire id");
    let mounted = mounted_from_registry_session(
        &gateway,
        &session,
        Arc::new(CompactSession::new(false, false)),
        false,
        true,
    );
    registry.insert(13, mounted);
    gateway.set_reject_next_opens(1000);

    gateway.send_close_notice(wire_session_id, SessionCloseReason::RouteLost);
    wait_for(|| session.status().reconnecting);
    assert!(registry.cleanup_device_ids().is_empty());

    session.close().expect("close should succeed");
    registry.clear();
}

#[test]
fn network_mount_registry_event_keeps_gateway_shutdown_reconnect_session() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session = open_registry_session(
        &registry,
        &gateway,
        206,
        ReconnectPolicy::Auto,
        test_codec(),
    );
    let mounted = mounted_from_registry_session(
        &gateway,
        &session,
        Arc::new(CompactSession::new(false, false)),
        false,
        true,
    );
    registry.insert(17, mounted);
    gateway.set_reject_next_opens(1000);

    gateway.broadcast_close_notice(SessionCloseReason::GatewayShutdown);
    wait_for(|| session.status().reconnecting);
    assert!(registry.cleanup_device_ids().is_empty());

    session.close().expect("close should succeed");
    registry.clear();
}

#[test]
fn network_mount_registry_event_marks_fixed_remote_close_for_cleanup() {
    let gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session = open_registry_session(
        &registry,
        &gateway,
        203,
        ReconnectPolicy::Disabled,
        test_codec(),
    );
    let wire_session_id = gateway
        .last_wire_session_id()
        .expect("opened session should have a wire id");
    let mounted = mounted_from_registry_session(
        &gateway,
        &session,
        Arc::new(CompactSession::new(false, false)),
        false,
        false,
    );
    registry.insert(14, mounted);

    gateway.send_close_notice(wire_session_id, SessionCloseReason::RouteLost);
    wait_for(|| session.status().lifecycle == SessionLifecycleState::Terminal);
    assert_eq!(registry.cleanup_device_ids(), vec![14]);

    session.close().expect("close should succeed");
    registry.clear();
}

#[test]
fn network_mount_registry_event_marks_only_fixed_sessions_on_disconnect() {
    let fixed_gateway =
        MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
            .expect("fixed gateway should start");
    let auto_gateway =
        MockGateway::start(MockGatewayConfig::new("B1b2C3d4E5f6G7h8", 4096, false))
            .expect("auto gateway should start");
    let registry = NetworkMountRegistry::default();
    let fixed_session = open_registry_session(
        &registry,
        &fixed_gateway,
        204,
        ReconnectPolicy::Disabled,
        test_codec(),
    );
    let auto_session = open_registry_session(
        &registry,
        &auto_gateway,
        205,
        ReconnectPolicy::Auto,
        test_codec(),
    );
    registry.insert(
        15,
        mounted_from_registry_session(
            &fixed_gateway,
            &fixed_session,
            Arc::new(CompactSession::new(false, false)),
            false,
            false,
        ),
    );
    registry.insert(
        16,
        mounted_from_registry_session(
            &auto_gateway,
            &auto_session,
            Arc::new(CompactSession::new(false, false)),
            false,
            true,
        ),
    );
    auto_gateway.set_reject_next_opens(1000);

    fixed_gateway.drop_connections();
    auto_gateway.drop_connections();
    wait_for(|| {
        fixed_session.status().lifecycle == SessionLifecycleState::Terminal
            && auto_session.status().reconnecting
    });
    assert_eq!(registry.cleanup_device_ids(), vec![15]);

    fixed_session.close().expect("fixed close");
    auto_session.close().expect("auto close");
    registry.clear();
}
