use super::mount::MountedNetworkDisk;
use super::mount::NetworkMountRegistry;
use super::mount::close_session_for_cleanup;
use super::mount::collect_cleanup_target_ids;
use super::types::NetworkMountResult;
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
    assert_eq!(registry.take_data_changed_target_ids(), vec![8]);
    assert!(registry.take_data_changed_target_ids().is_empty());

    mount.shutdown();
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
    assert_eq!(adopt_call, Some((7, Duration::from_secs(3))));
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
