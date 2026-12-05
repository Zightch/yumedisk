use super::capture::DiskCapture;
use super::mount::MountedNetworkDisk;
use super::mount::NetworkMountRegistry;
use super::mount::close_session_for_cleanup;
use super::mount::collect_cleanup_target_ids;
use super::types::NetworkMountResult;
use super::CliHost;
use backend_rust::BackendContext;
use host_media::NetworkCacheDefaults;
use network_core::client::DiskSession;
use network_core::client::GatewayConnection;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::config::ServerUrl;
use network_core::test_support::clear_session;
use network_core::test_support::expect_client_hello;
use network_core::test_support::is_session_active;
use network_core::test_support::stage_connection;
use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::net::TcpListener;
use std::sync::Arc;
use std::thread;
use std::time::Duration;

struct ConnectedMountHarness {
    mounted: MountedNetworkDisk,
    connection: Arc<GatewayConnection>,
    server: thread::JoinHandle<()>,
}

impl ConnectedMountHarness {
    fn shutdown(self) {
        let _ = self.connection.close();
        let _ = self.server.join();
    }
}

/// 测试里复现生产路径：先 peek，再对每个 target 调用 consume。
fn drain_pending_data_changed(registry: &NetworkMountRegistry) -> Vec<u32> {
    let target_ids = registry.peek_data_changed_target_ids();
    for target_id in &target_ids {
        registry.consume_data_changed_target(*target_id);
    }
    target_ids
}

fn default_runtime_config_handle() -> NetworkRuntimeConfigHandle {
    NetworkRuntimeConfigHandle::default()
}

fn connected_mount(_target_id: u32, disk_id: &str, session_id: u64) -> ConnectedMountHarness {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        thread::sleep(Duration::from_millis(200));
    });

    let connection = stage_connection(&format!("zydn://{address}"), session_id);
    connection.connect().expect("connect should succeed");
    let session = DiskSession::new(
        connection.clone(),
        session_id,
        default_runtime_config_handle(),
    )
    .expect("session should build");
    ConnectedMountHarness {
        mounted: MountedNetworkDisk {
            server_url: connection.server_url().to_string(),
            disk_id: disk_id.to_string(),
            remote_backend_id: [0u8; 16],
            session,
            disk_size_bytes: 4096,
            read_only: false,
            cache_enabled: false,
            reconnect_enabled: false,
        },
        connection,
        server,
    }
}

#[test]
fn collect_cleanup_target_ids_includes_explicit_pending_targets() {
    let mount = connected_mount(3, "A1b2C3d4E5f6G7h8", 77);
    let mounted_network_disks = BTreeMap::from([(3, mount.mounted.clone())]);
    let pending_cleanup_targets = BTreeSet::from([3]);

    assert_eq!(
        collect_cleanup_target_ids(&mounted_network_disks, &pending_cleanup_targets),
        vec![3]
    );

    mount.shutdown();
}

#[test]
fn collect_cleanup_target_ids_includes_connection_loss() {
    let connection = stage_connection("zydn://127.0.0.1:1", 77);
    let session = DiskSession::new(connection, 77, default_runtime_config_handle())
        .expect("session should build");
    let mounted_network_disks = BTreeMap::from([(
        4,
        MountedNetworkDisk {
            server_url: "zydn://127.0.0.1:1".to_string(),
            disk_id: "A1b2C3d4E5f6G7h8".to_string(),
            remote_backend_id: [0u8; 16],
            session,
            disk_size_bytes: 4096,
            read_only: false,
            cache_enabled: false,
            reconnect_enabled: false,
        },
    )]);

    assert_eq!(
        collect_cleanup_target_ids(&mounted_network_disks, &BTreeSet::new()),
        vec![4]
    );
}

#[test]
fn collect_cleanup_target_ids_keeps_reconnecting_sessions_during_connection_loss() {
    let connection = stage_connection("zydn://127.0.0.1:1", 77);
    let session = DiskSession::new(connection, 77, default_runtime_config_handle())
        .expect("session should build");
    let mounted_network_disks = BTreeMap::from([(
        4,
        MountedNetworkDisk {
            server_url: "zydn://127.0.0.1:1".to_string(),
            disk_id: "A1b2C3d4E5f6G7h8".to_string(),
            remote_backend_id: [0u8; 16],
            session,
            disk_size_bytes: 4096,
            read_only: false,
            cache_enabled: false,
            reconnect_enabled: true,
        },
    )]);

    assert!(collect_cleanup_target_ids(&mounted_network_disks, &BTreeSet::new()).is_empty());
}

#[test]
fn collect_cleanup_target_ids_includes_terminal_sessions() {
    let mount = connected_mount(5, "A1b2C3d4E5f6G7h8", 88);
    clear_session(&mount.connection, 88);
    let _ = mount
        .mounted
        .session
        .ensure_usable()
        .expect_err("cleared session should fail");
    let mounted_network_disks = BTreeMap::from([(5, mount.mounted.clone())]);

    assert_eq!(
        collect_cleanup_target_ids(&mounted_network_disks, &BTreeSet::new()),
        vec![5]
    );

    mount.shutdown();
}

#[test]
fn network_mount_registry_updates_runtime_config_for_live_sessions() {
    let mount = connected_mount(9, "A1b2C3d4E5f6G7h8", 102);
    let registry = NetworkMountRegistry::default();
    registry.insert(9, mount.mounted.clone());

    registry.set_runtime_config(NetworkRuntimeConfig {
        compression_enabled: true,
    });

    assert_eq!(
        mount.mounted.session.runtime_config(),
        NetworkRuntimeConfig {
            compression_enabled: true,
        }
    );

    mount.shutdown();
}

#[test]
fn network_mount_registry_tracks_mounts_and_cleanup_marks() {
    let mount = connected_mount(6, "A1b2C3d4E5f6G7h8", 99);
    let registry = NetworkMountRegistry::default();
    registry.insert(6, mount.mounted.clone());

    assert_eq!(
        registry.network_mounts(),
        vec![NetworkMountResult {
            target_id: 6,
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
    assert_eq!(registry.cleanup_target_ids(), vec![6]);

    let taken = registry.take(6).expect("mount should exist");
    assert_eq!(taken.session.session_id(), 99);
    registry.clear_cleanup_mark(6);
    assert!(registry.network_mounts().is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_reuses_one_runtime_connection() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener
        .local_addr()
        .expect("local address should be available");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        expect_client_hello(&mut stream);
        thread::sleep(Duration::from_millis(100));
    });

    let registry = NetworkMountRegistry::default();
    let server_url =
        ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
    let first = registry
        .acquire_connection(&server_url)
        .expect("first connection should succeed");
    let second = registry
        .acquire_connection(&server_url)
        .expect("second connection should reuse the runtime");
    assert!(Arc::ptr_eq(&first, &second));

    registry.clear();
    server.join().expect("server should join");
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
        .ensure_unique_mount(&mount.mounted.server_url, "B1b2C3d4E5f6G7h8", [0u8; 16])
        .expect_err("duplicate backend should fail");
    assert_eq!(duplicate_backend, "duplicate remote backend");

    let other_server =
        registry.ensure_unique_mount("zydn://127.0.0.1:2", &mount.mounted.disk_id, [0u8; 16]);
    assert!(other_server.is_ok());

    mount.shutdown();
}

#[test]
fn network_mount_registry_tracks_pending_data_changed_targets() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let registry = NetworkMountRegistry::default();
    registry.insert(8, mount.mounted.clone());

    registry.mark_session_data_changed(&mount.mounted.server_url, 101);
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_keeps_data_changed_notice_that_arrives_before_insert() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let registry = NetworkMountRegistry::default();

    /* 建盘成功但还没 insert：通知先到，target 还不存在。 */
    registry.mark_session_data_changed(&mount.mounted.server_url, 101);

    /* insert 时按 session 补标 target，通知不能丢。 */
    registry.insert(8, mount.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);

    /* 通知取走后，同 session 的新 target 不再收到这次通知。 */
    let late = MountedNetworkDisk::new(
        mount.mounted.server_url.clone(),
        "B1b2C3d4E5f6G7h8".to_string(),
        [1u8; 16],
        mount.mounted.session.clone(),
        4096,
        false,
        false,
        false,
    );
    registry.insert(9, late);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_marks_every_target_of_a_pending_session() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let second = MountedNetworkDisk::new(
        mount.mounted.server_url.clone(),
        "B1b2C3d4E5f6G7h8".to_string(),
        [1u8; 16],
        mount.mounted.session.clone(),
        4096,
        false,
        false,
        false,
    );
    let registry = NetworkMountRegistry::default();

    /* 同一 session 的 data-changed 通知先于两个 target 的登记。 */
    registry.mark_session_data_changed(&mount.mounted.server_url, 101);
    registry.insert(8, mount.mounted.clone());
    registry.insert(9, second);

    let mut target_ids = drain_pending_data_changed(&registry);
    target_ids.sort_unstable();
    assert_eq!(target_ids, vec![8, 9]);

    mount.shutdown();
}

#[test]
fn network_mount_registry_keeps_unrelated_pending_session_when_consuming_targets() {
    let pending = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let ready = connected_mount(9, "B1b2C3d4E5f6G7h8", 102);
    let registry = NetworkMountRegistry::default();

    /* session A 的通知先到，但 A 还没 insert；session B 已挂载并被标记。 */
    registry.mark_session_data_changed(&pending.mounted.server_url, 101);
    registry.insert(9, ready.mounted.clone());
    registry.mark_session_data_changed(&ready.mounted.server_url, 102);

    /* 取 B 的通知不能把 A 的待处理 session 一起清掉。 */
    assert_eq!(drain_pending_data_changed(&registry), vec![9]);

    registry.insert(8, pending.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);

    pending.shutdown();
    ready.shutdown();
}

#[test]
fn network_mount_registry_does_not_replay_consumed_notice_to_late_target() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let registry = NetworkMountRegistry::default();

    registry.mark_session_data_changed(&mount.mounted.server_url, 101);
    registry.insert(8, mount.mounted.clone());
    assert_eq!(drain_pending_data_changed(&registry), vec![8]);

    /* 通知已经被 target 8 消费；之后同 session 的新 target 不再收到旧通知。 */
    let late = MountedNetworkDisk::new(
        mount.mounted.server_url.clone(),
        "B1b2C3d4E5f6G7h8".to_string(),
        [1u8; 16],
        mount.mounted.session.clone(),
        4096,
        false,
        false,
        false,
    );
    registry.insert(9, late);
    assert!(drain_pending_data_changed(&registry).is_empty());

    mount.shutdown();
}

#[test]
fn network_mount_registry_marks_late_target_when_session_peer_is_already_mounted() {
    let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let late = MountedNetworkDisk::new(
        mount.mounted.server_url.clone(),
        "B1b2C3d4E5f6G7h8".to_string(),
        [1u8; 16],
        mount.mounted.session.clone(),
        4096,
        false,
        false,
        false,
    );
    let registry = NetworkMountRegistry::default();
    registry.insert(8, mount.mounted.clone());

    /* A 已挂载、B 还没 insert 时收到 session 通知。 */
    registry.mark_session_data_changed(&mount.mounted.server_url, 101);

    registry.insert(9, late);
    let mut target_ids = drain_pending_data_changed(&registry);
    target_ids.sort_unstable();
    assert_eq!(target_ids, vec![8, 9]);

    mount.shutdown();
}

#[test]
fn network_data_changed_notify_failure_keeps_failed_and_remaining_targets_pending() {
    let first = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
    let second = connected_mount(9, "B1b2C3d4E5f6G7h8", 102);
    let registry = NetworkMountRegistry::default();
    registry.insert(8, first.mounted.clone());
    registry.insert(9, second.mounted.clone());
    registry.mark_session_data_changed(&first.mounted.server_url, 101);
    registry.mark_session_data_changed(&second.mounted.server_url, 102);

    let mut host = CliHost {
        context: Arc::new(BackendContext::new()),
        network_mounts: registry,
        network_cache_defaults: NetworkCacheDefaults::default(),
        network_runtime_config: NetworkRuntimeConfig::default(),
        disabled_targets: BTreeSet::new(),
        disk_capture: Arc::new(DiskCapture::default()),
        _diagnostic_registrations: crate::diagnostics::SnapshotRegistrations::default(),
    };

    /* 第一个 target 通知失败：调用返回错误，剩余 target 不能被提前消费。 */
    let mut attempts = Vec::new();
    let error = host
        .apply_network_data_changed_with(|_host, target_id, error_text| {
            attempts.push(target_id);
            *error_text = "notify-failed".to_string();
            false
        })
        .expect_err("first notification should fail");
    assert_eq!(attempts, vec![8]);
    assert!(error.contains("target=8"));
    assert_eq!(host.network_mounts.peek_data_changed_target_ids(), vec![8, 9]);

    /* 下一轮重试：失败的和未处理的 target 都能被成功处理。 */
    let mut notified = Vec::new();
    let changed = host
        .apply_network_data_changed_with(|_host, target_id, _error_text| {
            notified.push(target_id);
            true
        })
        .expect("retry should succeed");
    assert_eq!(notified, vec![8, 9]);
    assert_eq!(changed, vec![8, 9]);
    assert!(host.network_mounts.peek_data_changed_target_ids().is_empty());

    first.shutdown();
    second.shutdown();
}

#[test]
fn network_mount_registry_closes_sessions_before_backend_shutdown() {
    let mount = connected_mount(11, "A1b2C3d4E5f6G7h8", 123);
    let registry = NetworkMountRegistry::default();
    registry.insert(11, mount.mounted.clone());

    registry.close_sessions();

    assert!(mount.mounted.session.is_closed());
    assert!(!is_session_active(&mount.connection, 123));

    registry.clear();
    mount.server.join().expect("server should join");
}

#[test]
fn network_mount_registry_releases_unmanaged_connection_after_session_close() {
    let mount = connected_mount(10, "A1b2C3d4E5f6G7h8", 122);
    let registry = NetworkMountRegistry::default();

    clear_session(&mount.connection, 122);
    registry.release_connection_after_session_close(&mount.connection);

    assert!(!mount.connection.is_connected());

    mount.shutdown();
}

#[test]
fn close_session_for_cleanup_marks_cleared_session_as_closed() {
    let connection = stage_connection("zydn://127.0.0.1:1", 123);
    let session = DiskSession::new(connection.clone(), 123, default_runtime_config_handle())
        .expect("session should build");

    clear_session(&connection, 123);

    assert!(close_session_for_cleanup(&session));
    assert!(session.is_closed());
    assert!(!is_session_active(&connection, 123));
}

#[test]
fn stop_pending_adopts_staging_and_reports_success() {
    let mut adopt_call = None;
    let mut report_call = None;

    let ack = super::poll::adopt_staging_and_ack(
        7,
        |target_id, timeout| {
            adopt_call = Some((target_id, timeout));
            Some((4, 2))
        },
        |target_id, status, adopted, remaining| {
            report_call = Some((target_id, status, adopted, remaining));
            true
        },
    );

    assert_eq!(
        ack,
        super::poll::AdoptAck::Accepted {
            adopted: 4,
            remaining: 2,
        }
    );
    assert_eq!(adopt_call, Some((7, Duration::from_secs(2))));
    assert_eq!(report_call, Some((7, 0, 4, 2)));
}

#[test]
fn stop_pending_ack_failure_reports_ack_lost() {
    let ack = super::poll::adopt_staging_and_ack(
        9,
        |_target_id, _timeout| Some((3, 0)),
        |_target_id, _status, _adopted, _remaining| false,
    );

    assert_eq!(ack, super::poll::AdoptAck::AckLost);
}

#[test]
fn stop_pending_failure_reports_nonzero_status() {
    let mut report_call = None;

    let ack = super::poll::adopt_staging_and_ack(
        8,
        |_target_id, _timeout| None,
        |target_id, status, adopted, remaining| {
            report_call = Some((target_id, status, adopted, remaining));
            true
        },
    );

    assert_eq!(ack, super::poll::AdoptAck::Rejected);
    let (target_id, status, adopted, remaining) = report_call.expect("report should be called");
    assert_eq!(target_id, 8);
    assert_ne!(status, 0);
    assert_eq!((adopted, remaining), (0, 0));
}
