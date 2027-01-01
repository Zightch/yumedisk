use std::collections::BTreeMap;
use std::sync::Arc;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use compact::CompactSession;
use host_media::CompactCodec;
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
use super::mount::CompactUpdateError;
use super::mount::MountedNetworkDisk;
use super::mount::NetworkMountRegistry;
use super::mount::collect_cleanup_device_ids;
use super::types::CreateLocalDiskRequest;
use super::types::CreateLocalDiskSource;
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

fn drain_pending_data_changed(registry: &NetworkMountRegistry) -> Vec<u32> {
    registry.notify_changes(|_| Ok(())).unwrap()
}

#[test]
fn notification_during_delivery_survives_success() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();
    registry.insert(8, mount.mounted.clone());
    let id = LogicalSessionId::new(8);
    registry.mark_session_data_changed(id);
    registry
        .notify_changes(|_| {
            registry.mark_session_data_changed(id);
            Ok(())
        })
        .unwrap();
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);
    mount.shutdown();
}

#[test]
fn delayed_media_callback_cannot_remove_a_reused_devid() {
    let old = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let current = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();
    registry.insert(8, old.mounted.clone());
    let late_callback = old.mounted.cleanup_marker();
    registry.take(8);
    registry.insert(8, current.mounted.clone());
    late_callback();
    assert!(registry.cleanup_device_ids().is_empty());
    old.shutdown();
    current.shutdown();
}

#[test]
fn failed_mount_does_not_clear_a_published_disk() {
    let registry = NetworkMountRegistry::default();
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8");
    registry.insert(8, mount.mounted.clone());
    registry.mark_session_data_changed(LogicalSessionId::new(8));
    registry.forget_failed_mount(8);
    assert!(registry.mounted(8).is_some());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);
    mount.shutdown();
}

#[test]
fn failed_detach_keeps_the_registration_and_pending_changes() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();
    registry.insert(8, mount.mounted.clone());
    (mount.mounted.cleanup_marker())();
    registry.mark_session_data_changed(LogicalSessionId::new(8));
    let host = test_host(registry.clone());
    assert!(host.remove_disk(8).is_err());
    assert_eq!(registry.cleanup_device_ids(), vec![8]);
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);
    assert!(mount.mounted.session.status().connection_available);
    mount.shutdown();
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
    runtime.open_session(request).expect("session should open")
}

fn connected_mount_with_reconnect(
    device_id: u32,
    disk_id: &str,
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
    /* 当前不变量：网络挂载的 logical session id 就是 devid。 */
    let session = open_test_session(
        &gateway,
        &runtime,
        u64::from(device_id),
        reconnect,
        test_codec(),
    );
    let mounted = MountedNetworkDisk::new(
        gateway.server_url().as_str().to_string(),
        session,
        Arc::new(CompactSession::new(false, false)),
        false,
        reconnect_enabled,
    );
    ConnectedMountHarness {
        mounted,
        gateway,
        runtime,
    }
}

fn connected_mount(device_id: u32, disk_id: &str) -> ConnectedMountHarness {
    connected_mount_with_reconnect(device_id, disk_id, false)
}

fn mounted_from_registry_session(
    gateway: &MockGateway,
    session: &DiskSession,
    compact: Arc<CompactSession>,
    cache_enabled: bool,
    reconnect_enabled: bool,
) -> MountedNetworkDisk {
    MountedNetworkDisk::new(
        gateway.server_url().as_str().to_string(),
        session.clone(),
        compact,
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

fn test_host(registry: NetworkMountRegistry) -> CliHost {
    test_host_with_img_host(registry, img_host::ImgHost::empty())
}

fn test_host_with_img_host(registry: NetworkMountRegistry, img_host: img_host::ImgHost) -> CliHost {
    let context = Arc::new(SessionSlot::new());
    let _diagnostic_registrations = super::register_backend_diagnostics(&context, || {
        Some(super::NetworkMountDiagnosticSnapshot::default())
    });
    CliHost {
        context,
        network_mounts: registry,
        network_cache_defaults: Default::default(),
        disk_changes: Default::default(),
        disk_capture: Arc::new(DiskCapture::default()),
        img_host,
        _diagnostic_registrations,
    }
}

#[test]
fn session_slot_starts_closed_without_opening_backend_session() {
    let slot = SessionSlot::new();
    assert!(!slot.is_open());
    assert_eq!(slot.session_state_text(), "lifecycle=closed");
    assert!(slot.snapshot_disks().is_empty());
    assert!(slot.stats().is_none());
}

#[test]
fn session_slot_shared_create_disk_maps_session_not_open() {
    let slot = SessionSlot::new();
    let media: Arc<dyn host_media::Media> = Arc::new(
        host_media::DenseMemoryMedia::with_page_delivery(4096, false).expect("dense media"),
    );
    let failure = slot
        .create_disk(backend_rust::DiskParams::default(), media)
        .expect_err("closed session must reject create");
    assert_eq!(failure.code, "session-not-open");
}

#[test]
fn mount_result_reads_disk_id_size_and_read_only_from_session() {
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 8192, true))
        .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let compact = Arc::new(CompactSession::new(true, false));
    let session = open_registry_session(
        &registry,
        &gateway,
        5,
        ReconnectPolicy::Disabled,
        Arc::new(CompactCodec::new(Arc::clone(&compact))),
    );
    let metadata = session.metadata();
    let mounted =
        mounted_from_registry_session(&gateway, &session, Arc::clone(&compact), true, false);
    registry.insert(5, mounted);

    let results = registry.network_mounts();
    assert_eq!(
        results,
        vec![NetworkMountResult {
            device_id: 5,
            server_url: gateway.server_url().as_str().to_string(),
            disk_id: session.remote_disk_id().to_string(),
            session_id: 5,
            disk_size_bytes: metadata.disk_size_bytes,
            read_only: metadata.read_only,
            cache_enabled: true,
            reconnect_enabled: false,
        }]
    );
    assert_eq!(metadata.disk_size_bytes, 8192);
    assert!(
        metadata.read_only,
        "read_only must come from session metadata"
    );

    session.close().expect("close should succeed");
    registry.clear();
}

#[test]
fn collect_cleanup_device_ids_includes_explicit_pending_devids() {
    let mount = connected_mount(3, "A1b2C3d4E5f6G7h8");
    let mounted_network_disks = BTreeMap::from([(3, mount.mounted.clone())]);
    (mount.mounted.cleanup_marker())();

    assert_eq!(collect_cleanup_device_ids(&mounted_network_disks), vec![3]);

    mount.shutdown();
}

#[test]
fn collect_cleanup_device_ids_includes_connection_loss() {
    let mount = connected_mount_with_reconnect(4, "A1b2C3d4E5f6G7h8", false);
    mount.gateway.drop_connections();
    wait_for(|| !mount.mounted.session.status().connection_available);
    let mounted_network_disks = BTreeMap::from([(4, mount.mounted.clone())]);

    assert_eq!(collect_cleanup_device_ids(&mounted_network_disks), vec![4]);

    mount.shutdown();
}

#[test]
fn collect_cleanup_device_ids_keeps_reconnecting_sessions_during_connection_loss() {
    let mount = connected_mount_with_reconnect(4, "A1b2C3d4E5f6G7h8", true);
    mount.gateway.set_reject_next_opens(1000);
    mount.gateway.drop_connections();
    wait_for(|| mount.mounted.session.status().reconnecting);
    let mounted_network_disks = BTreeMap::from([(4, mount.mounted.clone())]);

    assert!(collect_cleanup_device_ids(&mounted_network_disks).is_empty());

    mount.shutdown();
}

#[test]
fn collect_cleanup_device_ids_includes_terminal_sessions() {
    let mount = connected_mount(5, "A1b2C3d4E5f6G7h8");
    let wire_session_id = mount
        .gateway
        .last_wire_session_id()
        .expect("opened session should have a wire id");
    mount
        .gateway
        .send_close_notice(wire_session_id, SessionCloseReason::UpstreamSessionClosed);
    wait_for(|| mount.mounted.session.status().lifecycle == SessionLifecycleState::Terminal);
    let mounted_network_disks = BTreeMap::from([(5, mount.mounted.clone())]);

    assert_eq!(collect_cleanup_device_ids(&mounted_network_disks), vec![5]);

    mount.shutdown();
}

#[test]
fn network_mount_registry_updates_compression_only_for_requested_devid() {
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
        .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let compact_selected = Arc::new(CompactSession::new(false, false));
    let selected = open_registry_session(
        &registry,
        &gateway,
        9,
        ReconnectPolicy::Auto,
        Arc::new(CompactCodec::new(Arc::clone(&compact_selected))),
    );
    let compact_other = Arc::new(CompactSession::new(false, false));
    let other = open_registry_session(
        &registry,
        &gateway,
        10,
        ReconnectPolicy::Auto,
        Arc::new(CompactCodec::new(Arc::clone(&compact_other))),
    );
    registry.insert(
        9,
        mounted_from_registry_session(
            &gateway,
            &selected,
            Arc::clone(&compact_selected),
            false,
            false,
        ),
    );
    registry.insert(
        10,
        mounted_from_registry_session(&gateway, &other, Arc::clone(&compact_other), false, false),
    );
    assert_eq!(selected.compact_version(), Some(0));
    assert_eq!(other.compact_version(), Some(0));

    let outcome = registry
        .set_compact_compression(9, true)
        .expect("compress selected disk");
    assert_eq!(outcome.device_id, 9);
    assert!(outcome.compression_enabled);
    assert!(outcome.refreshed);
    assert_eq!(outcome.compact_version, Some(2));
    assert_eq!(compact_selected.advertised_versions(), vec![0, 1, 2]);
    assert_eq!(selected.compact_version(), Some(2));
    /* 另一个盘的 compact 配置和会话版本都不受影响。 */
    assert!(!compact_other.compression_enabled());
    assert_eq!(compact_other.advertised_versions(), vec![0]);
    assert_eq!(other.compact_version(), Some(0));

    let same = registry
        .set_compact_compression(9, true)
        .expect("same version");
    assert!(!same.refreshed);
    assert_eq!(selected.compact_version(), Some(2));

    let disabled = registry.set_compact_compression(9, false).expect("disable");
    assert!(disabled.refreshed);
    assert_eq!(disabled.compact_version, Some(0));
    assert_eq!(compact_selected.advertised_versions(), vec![0]);

    assert!(matches!(
        registry.set_compact_compression(99, true),
        Err(CompactUpdateError::NotMounted)
    ));

    selected.close().expect("close should succeed");
    other.close().expect("close should succeed");
    registry.clear();
}

#[test]
fn host_compact_rejects_unknown_devid() {
    let host = test_host(NetworkMountRegistry::default());
    let error = host
        .set_network_disk_compact(77, true)
        .expect_err("unknown devid must fail");
    assert_eq!(error, "unknown devid: 77");
}

#[test]
fn network_mount_registry_tracks_mounts_and_cleanup_marks() {
    let mount = connected_mount(6, "A1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();
    registry.insert(6, mount.mounted.clone());

    assert_eq!(
        registry.network_mounts(),
        vec![NetworkMountResult {
            device_id: 6,
            server_url: mount.mounted.server_url.clone(),
            disk_id: mount.mounted.session.remote_disk_id().to_string(),
            session_id: 6,
            disk_size_bytes: mount.mounted.session.metadata().disk_size_bytes,
            read_only: mount.mounted.session.metadata().read_only,
            cache_enabled: false,
            reconnect_enabled: false,
        }]
    );

    (mount.mounted.cleanup_marker())();
    assert_eq!(registry.cleanup_device_ids(), vec![6]);

    let taken = registry.take(6).expect("mount should exist");
    assert_eq!(taken.session.session_id(), 6);
    assert!(registry.network_mounts().is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_reuses_one_runtime_connection() {
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
        .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let first = open_registry_session(&registry, &gateway, 1, ReconnectPolicy::Auto, test_codec());
    let second = open_registry_session(&registry, &gateway, 2, ReconnectPolicy::Auto, test_codec());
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
    let mount = connected_mount(7, "A1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();
    registry.insert(7, mount.mounted.clone());
    let disk_id = mount.mounted.session.remote_disk_id().to_string();
    let backend_id = mount.mounted.session.metadata().backend_id;

    let duplicate_disk = registry
        .ensure_unique_mount(&mount.mounted.server_url, &disk_id, [1u8; 16])
        .expect_err("duplicate disk should fail");
    assert_eq!(duplicate_disk, "duplicate remote disk");

    let duplicate_backend = registry
        .ensure_unique_mount(&mount.mounted.server_url, "B1b2C3d4E5f6G7h8", backend_id)
        .expect_err("duplicate backend should fail");
    assert_eq!(duplicate_backend, "duplicate remote backend");

    let other_server = registry.ensure_unique_mount("zydn://127.0.0.1:2", &disk_id, [0u8; 16]);
    assert!(other_server.is_ok());

    mount.shutdown();
}

#[test]
fn network_mount_registry_tracks_pending_data_changed_device_ids() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();
    registry.insert(8, mount.mounted.clone());

    registry.mark_session_data_changed(LogicalSessionId::new(8));
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_keeps_data_changed_notice_that_arrives_before_insert() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();

    /* 建盘成功但还没 insert：通知先到，devid 还不存在。逻辑会话 id == devid。 */
    registry.mark_session_data_changed(LogicalSessionId::new(8));
    assert!(
        registry.peek_data_changed_device_ids().is_empty(),
        "unmounted devid must not be reported before insert"
    );

    /* insert 后通知不能丢。 */
    registry.insert(8, mount.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_keeps_unrelated_pending_devid_when_consuming_another() {
    let pending = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let ready = connected_mount(9, "B1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();

    /* devid 8 的通知先到，但 8 还没 insert；devid 9 已挂载并被标记。 */
    registry.mark_session_data_changed(LogicalSessionId::new(8));
    registry.insert(9, ready.mounted.clone());
    registry.mark_session_data_changed(LogicalSessionId::new(9));

    /* 取 9 的通知不能把 8 的待处理记录一起清掉。 */
    assert_eq!(drain_pending_data_changed(&registry), vec![9]);

    registry.insert(8, pending.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);

    pending.shutdown();
    ready.shutdown();
}

#[test]
fn network_data_changed_notify_failure_keeps_failed_and_remaining_devids_pending() {
    let first = connected_mount(8, "A1b2C3d4E5f6G7h8");
    let second = connected_mount(9, "B1b2C3d4E5f6G7h8");
    let registry = NetworkMountRegistry::default();
    registry.insert(8, first.mounted.clone());
    registry.insert(9, second.mounted.clone());
    registry.mark_session_data_changed(LogicalSessionId::new(8));
    registry.mark_session_data_changed(LogicalSessionId::new(9));

    let host = test_host(registry);

    /* 第一个 devid 通知失败：调用返回错误，剩余 devid 不能被提前消费。 */
    let mut attempts = Vec::new();
    let error = host
        .network_mounts
        .notify_changes(|device_id| {
            attempts.push(device_id);
            Err("notify-failed".to_string())
        })
        .expect_err("first notification should fail");
    assert_eq!(attempts, vec![8]);
    assert!(error.contains("devid=8"));
    assert_eq!(
        host.network_mounts.peek_data_changed_device_ids(),
        vec![8, 9]
    );

    /* 下一轮重试：失败的和未处理的 devid 都能被成功处理。 */
    let mut notified = Vec::new();
    let changed = host
        .network_mounts
        .notify_changes(|device_id| {
            notified.push(device_id);
            Ok(())
        })
        .expect("retry should succeed");
    assert_eq!(notified, vec![8, 9]);
    assert_eq!(changed, vec![8, 9]);
    assert!(
        host.network_mounts
            .peek_data_changed_device_ids()
            .is_empty()
    );

    first.shutdown();
    second.shutdown();
}

#[test]
fn network_mount_registry_closes_sessions_before_backend_shutdown() {
    let mount = connected_mount(11, "A1b2C3d4E5f6G7h8");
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
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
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
fn network_mount_registry_event_marks_data_changed_devid() {
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
        .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session = open_registry_session(
        &registry,
        &gateway,
        12,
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
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
        .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session =
        open_registry_session(&registry, &gateway, 13, ReconnectPolicy::Auto, test_codec());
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
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
        .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session =
        open_registry_session(&registry, &gateway, 17, ReconnectPolicy::Auto, test_codec());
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
    let gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
        .expect("gateway should start");
    let registry = NetworkMountRegistry::default();
    let session = open_registry_session(
        &registry,
        &gateway,
        14,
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
    let fixed_gateway = MockGateway::start(MockGatewayConfig::new("A1b2C3d4E5f6G7h8", 4096, false))
        .expect("fixed gateway should start");
    let auto_gateway = MockGateway::start(MockGatewayConfig::new("B1b2C3d4E5f6G7h8", 4096, false))
        .expect("auto gateway should start");
    let registry = NetworkMountRegistry::default();
    let fixed_session = open_registry_session(
        &registry,
        &fixed_gateway,
        15,
        ReconnectPolicy::Disabled,
        test_codec(),
    );
    let auto_session = open_registry_session(
        &registry,
        &auto_gateway,
        16,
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

fn file_disk_request(path: &std::path::Path) -> CreateLocalDiskRequest {
    CreateLocalDiskRequest {
        source: CreateLocalDiskSource::FilePath(path.to_string_lossy().into_owned()),
        read_only: false,
        page_delivery: false,
        sparse: false,
        queue_depth: None,
        read_worker_count: None,
        device_id: None,
        repair: false,
    }
}

#[test]
fn file_disk_errors_are_clear_for_raw_unknown_and_bad_plugins() {
    let unique = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .expect("clock")
        .as_nanos();
    let directory = std::env::temp_dir().join(format!(
        "rust-cli-file-disk-{}-{unique}",
        std::process::id()
    ));
    std::fs::create_dir_all(&directory).expect("create temp dir");

    std::fs::write(
        directory.join("yumedisk-img.badlib.dll"),
        b"not a dynamic library",
    )
    .expect("write bad plugin");
    let host = test_host_with_img_host(
        NetworkMountRegistry::default(),
        img_host::ImgHost::load_from_dir(&directory),
    );

    let bad_image = directory.join("disk.badlib");
    std::fs::write(&bad_image, vec![0u8; 512]).expect("write bad image");
    let error = host
        .create_local_disk(file_disk_request(&bad_image))
        .expect_err("bad plugin must reject the image");
    assert!(
        error.contains("no format matches extension .badlib"),
        "unexpected error: {error}"
    );
    assert!(
        error.contains("yumedisk-img.badlib.dll"),
        "bad plugin error must name the failed plugin: {error}"
    );

    let unknown = directory.join("disk.xyz");
    std::fs::write(&unknown, vec![0u8; 512]).expect("write unknown image");
    let error = host
        .create_local_disk(file_disk_request(&unknown))
        .expect_err("unknown extension must fail");
    assert!(
        error.contains("no format matches extension .xyz"),
        "unexpected error: {error}"
    );

    let missing = directory.join("missing.img");
    let error = host
        .create_local_disk(file_disk_request(&missing))
        .expect_err("missing file must fail");
    assert!(
        error.contains("file not found"),
        "unexpected error: {error}"
    );

    let empty = directory.join("empty.img");
    std::fs::write(&empty, b"").expect("write empty image");
    let error = host
        .create_local_disk(file_disk_request(&empty))
        .expect_err("empty raw file must fail");
    assert!(
        error.contains("raw file must not be empty"),
        "unexpected error: {error}"
    );

    /* Valid raw files reach disk creation; the closed test session rejects
    the backend call after the media opened successfully. */
    for name in ["disk.img", "disk.raw", "plain"] {
        let path = directory.join(name);
        std::fs::write(&path, vec![0u8; 512]).expect("write raw image");
        let error = host
            .create_local_disk(file_disk_request(&path))
            .expect_err("closed session must reject create after media open");
        assert_eq!(error, "session-not-open", "raw file {name}");
    }

    let _ = std::fs::remove_dir_all(&directory);
}
