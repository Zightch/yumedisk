//! Unified disk directory service tests.

use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use backend_rust::DiskCallbacks;
use backend_rust::DiskSnapshot;
use byteio::{ByteIo, Status};
use host_media::Media;

use super::CreateFileDiskRequest;
use super::CreateNewFileDiskRequest;
use super::RequestedMemoryMediaKind;
use super::UpdateDiskRequest;
use super::activity::cache_dirty;
use super::auto_mount::AutoMountOutcome;
use super::auto_mount::try_auto_mount;
use super::create::resolve_memory_create_policy;
use super::create::resolve_memory_kind;
use super::has_unflushed_writes;
use super::mount::stop_disk_sync_in_store;
use super::query::map_home_disk_list_item_snapshot;
use super::reconcile::finalize_syncing_runtimes;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::MemoryMediaKind;
use crate::state::network_client::NetworkClientState;
use host_runtime::session::SessionSlot;
use img_host::ImgHost;

#[test]
fn update_disk_rejects_configured_read_only_change_when_source_is_locked() {
    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        true,
    ));

    let error = update_disk_in_test(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: true,
            cache_enabled: Some(false),
            compression_enabled: Some(false),
        },
    )
    .expect_err("configured read only change should be rejected");

    assert_eq!(error.code, "disk-read-only-locked");
}

#[test]
fn home_disk_list_snapshot_uses_managed_cache_busy_for_mounted_network_disk() {
    let runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        true,
        false,
        false,
        false,
    );
    let mut snapshot = runtime.snapshot();
    snapshot.status = DiskRuntimeStatus::Mounted { device_id: 7 };
    let mut runtime_by_target = HashMap::new();
    runtime_by_target.insert(
        7,
        DiskSnapshot {
            device_id: 7,
            disk_handle: 0,
            disk_size_bytes: 4096,
            sector_size: 512,
            read_only: false,
            cache_busy: true,
            pending_write_fragments: 0,
            lifecycle_text: "running".to_string(),
            online: true,
        },
    );

    let item = map_home_disk_list_item_snapshot(snapshot, &runtime_by_target, &ImgHost::empty());

    assert!(item.cache_busy);
    assert!(item.unflushed_writes);
    assert!(matches!(item.media, DiskMediaConfig::Network { .. }));
}

#[test]
fn home_disk_list_snapshot_separates_cache_dirt_from_staged_fragments() {
    let runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        false,
    );
    let mut snapshot = runtime.snapshot();
    snapshot.status = DiskRuntimeStatus::Mounted { device_id: 7 };
    let mut runtime_by_target = HashMap::new();
    runtime_by_target.insert(
        7,
        DiskSnapshot {
            device_id: 7,
            disk_handle: 0,
            disk_size_bytes: 4096,
            sector_size: 512,
            read_only: false,
            cache_busy: false,
            pending_write_fragments: 3,
            lifecycle_text: "running".to_string(),
            online: true,
        },
    );

    let item = map_home_disk_list_item_snapshot(snapshot, &runtime_by_target, &ImgHost::empty());

    assert!(!item.cache_busy);
    assert!(item.unflushed_writes);
}

#[test]
fn home_disk_list_snapshot_resolves_file_format_from_img_host() {
    let runtime_by_target = HashMap::new();
    let raw_runtime = DiskRuntime::new_file(
        "disk-1".to_string(),
        "raw-disk".to_string(),
        false,
        false,
        "C:\\images\\disk.img".to_string(),
        4096,
        false,
        DiskRuntimeStatus::Unmounted,
        None,
    )
    .snapshot();
    let raw_item =
        map_home_disk_list_item_snapshot(raw_runtime, &runtime_by_target, &ImgHost::empty());
    assert_eq!(raw_item.file_format.as_deref(), Some("raw"));

    let unknown_runtime = DiskRuntime::new_file(
        "disk-2".to_string(),
        "unknown-disk".to_string(),
        false,
        false,
        "C:\\images\\disk.unknown".to_string(),
        4096,
        false,
        DiskRuntimeStatus::Unmounted,
        None,
    )
    .snapshot();
    let unknown_item =
        map_home_disk_list_item_snapshot(unknown_runtime, &runtime_by_target, &ImgHost::empty());
    assert_eq!(unknown_item.file_format, None);

    let network_runtime = DiskRuntime::new_network(
        "disk-3".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        false,
    )
    .snapshot();
    let network_item =
        map_home_disk_list_item_snapshot(network_runtime, &runtime_by_target, &ImgHost::empty());
    assert_eq!(network_item.file_format, None);
}

fn write_activity_snapshot(cache_busy: bool, pending_write_fragments: u32) -> DiskSnapshot {
    DiskSnapshot {
        device_id: 7,
        disk_handle: 0,
        disk_size_bytes: 4096,
        sector_size: 512,
        read_only: false,
        cache_busy,
        pending_write_fragments,
        lifecycle_text: "running".to_string(),
        online: true,
    }
}

#[test]
fn write_activity_treats_staged_fragments_as_unflushed() {
    let snapshot = write_activity_snapshot(false, 1);

    assert!(has_unflushed_writes(&snapshot));
}

#[test]
fn write_activity_is_idle_as_soon_as_the_last_write_is_flushed() {
    let snapshot = write_activity_snapshot(false, 0);

    assert!(!has_unflushed_writes(&snapshot));
}

#[test]
fn write_activity_treats_dirty_cache_as_unflushed() {
    let snapshot = write_activity_snapshot(true, 0);

    assert!(has_unflushed_writes(&snapshot));
}

#[test]
fn cache_dirty_ignores_staged_fragments() {
    let snapshot = write_activity_snapshot(false, 3);

    assert!(!cache_dirty(&snapshot));
}

#[test]
fn cache_dirty_tracks_the_media_cache() {
    let snapshot = write_activity_snapshot(true, 0);

    assert!(cache_dirty(&snapshot));
}

#[test]
fn update_disk_allows_renaming_when_source_is_locked() {
    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        true,
    ));

    update_disk_in_test(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "renamed-disk".to_string(),
            auto_mount: true,
            configured_read_only: false,
            cache_enabled: Some(false),
            compression_enabled: Some(false),
        },
    )
    .expect("rename should succeed");

    let runtime = runtime_store
        .find_runtime("disk-1")
        .expect("runtime should exist");
    assert_eq!(runtime.disk_name(), "renamed-disk");
    assert!(runtime.auto_mount());
    assert!(!runtime.configured_read_only());
    assert!(runtime.source_read_only());
}

#[test]
fn update_disk_rejects_cache_change_when_network_disk_is_mounted() {
    let mut runtime_store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime.set_network_options(false, false);
    runtime.set_mounted(7);
    runtime_store.insert_runtime(runtime);

    let error = update_disk_in_test(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: false,
            cache_enabled: Some(true),
            compression_enabled: Some(false),
        },
    )
    .expect_err("mounted network disk should reject cache edits");

    assert_eq!(error.code, "disk-network-cache-mounted");
}

#[test]
fn update_disk_allows_live_compression_change_without_touching_cache() {
    let mut runtime_store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime_store.insert_runtime(runtime);

    update_disk_in_test(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: false,
            cache_enabled: Some(false),
            compression_enabled: Some(true),
        },
    )
    .expect("compression edit should succeed");

    let runtime = runtime_store
        .find_runtime("disk-1")
        .expect("runtime should exist");
    assert_eq!(runtime.network_cache_enabled(), Some(false));
    assert_eq!(runtime.network_compression_enabled(), Some(true));
}

#[test]
fn update_disk_forces_cache_off_when_configured_read_only_is_enabled() {
    let mut runtime_store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        true,
        false,
        false,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime_store.insert_runtime(runtime);

    update_disk_in_test(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: true,
            cache_enabled: Some(false),
            compression_enabled: Some(false),
        },
    )
    .expect("configured read only should force cache off");

    let runtime = runtime_store
        .find_runtime("disk-1")
        .expect("runtime should exist");
    assert!(runtime.configured_read_only());
    assert_eq!(runtime.network_cache_enabled(), Some(false));
}

#[test]
fn update_disk_allows_mounted_read_only_change_to_force_cache_off() {
    let mut runtime_store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        true,
        false,
        false,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime.set_mounted(7);
    runtime_store.insert_runtime(runtime);

    update_disk_in_test(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: true,
            cache_enabled: Some(false),
            compression_enabled: Some(false),
        },
    )
    .expect("configured read only change should be allowed while mounted");

    let runtime = runtime_store
        .find_runtime("disk-1")
        .expect("runtime should exist");
    assert!(runtime.configured_read_only());
    assert_eq!(runtime.network_cache_enabled(), Some(false));
    assert_eq!(runtime.mounted_device_id(), Some(7));
}

#[test]
fn create_file_disk_rejects_duplicate_normalized_path() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_file_disk_duplicate.img");
    fs::write(&file_path, vec![0u8; 4096]).expect("test file should be created");

    create_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateFileDiskRequest {
            disk_name: "disk-1".to_string(),
            file_path: file_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
        },
    )
    .expect("first file disk should be created");

    let duplicate_path = file_path
        .parent()
        .expect("temp file should have parent")
        .join(".")
        .join(file_path.file_name().expect("temp file should have name"));
    let error = create_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateFileDiskRequest {
            disk_name: "disk-2".to_string(),
            file_path: duplicate_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
        },
    )
    .expect_err("duplicate file path should be rejected");

    assert_eq!(error.code, "file-disk-duplicate");

    let _ = fs::remove_file(file_path);
}

#[test]
fn create_new_file_disk_rejects_duplicate_runtime_path() {
    let mut runtime_store = DiskRuntimeStore::default();
    let duplicate_path = unique_test_file_path("create_new_file_disk_duplicate.img");

    runtime_store.insert_runtime(DiskRuntime::new_file(
        "disk-1".to_string(),
        "existing".to_string(),
        false,
        false,
        duplicate_path.display().to_string(),
        0,
        false,
        DiskRuntimeStatus::Invalid {
            reason: "placeholder".to_string(),
        },
        None,
    ));

    let error = create_new_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateNewFileDiskRequest {
            disk_name: "new".to_string(),
            file_path: duplicate_path.display().to_string(),
            capacity_mib: 1,
            file_format: "raw".to_string(),
            auto_mount: false,
        },
    )
    .expect_err("duplicate runtime path should reject new file disk creation");

    assert_eq!(error.code, "file-disk-duplicate");
}

#[test]
fn resolve_memory_kind_auto_switches_to_sparse_above_one_gib() {
    let mib = 1024 * 1024;
    assert_eq!(
        resolve_memory_kind(RequestedMemoryMediaKind::Auto, 1024 * mib),
        MemoryMediaKind::DenseMem
    );
    assert_eq!(
        resolve_memory_kind(RequestedMemoryMediaKind::Auto, 1024 * mib + 1),
        MemoryMediaKind::SparseMem
    );
}

#[test]
fn resolve_memory_kind_keeps_explicit_choice_above_one_gib() {
    let mib = 1024 * 1024;
    assert_eq!(
        resolve_memory_kind(RequestedMemoryMediaKind::DenseMem, 4096 * mib),
        MemoryMediaKind::DenseMem
    );
    assert_eq!(
        resolve_memory_kind(RequestedMemoryMediaKind::SparseMem, 512 * mib),
        MemoryMediaKind::SparseMem
    );
}

#[test]
fn memory_create_policy_reports_resolved_kind_and_dense_warning() {
    let auto_dense = resolve_memory_create_policy(RequestedMemoryMediaKind::Auto, 1024);
    assert_eq!(auto_dense.resolved_memory_kind, MemoryMediaKind::DenseMem);
    assert!(!auto_dense.dense_warning);
    assert_eq!(auto_dense.max_dense_memory_bytes, 1024 * 1024 * 1024);

    let auto_sparse = resolve_memory_create_policy(RequestedMemoryMediaKind::Auto, 1025);
    assert_eq!(auto_sparse.resolved_memory_kind, MemoryMediaKind::SparseMem);
    assert!(!auto_sparse.dense_warning);

    let explicit_dense = resolve_memory_create_policy(RequestedMemoryMediaKind::DenseMem, 2048);
    assert_eq!(
        explicit_dense.resolved_memory_kind,
        MemoryMediaKind::DenseMem
    );
    assert!(explicit_dense.dense_warning);
}

struct FakeMedia {
    busy: bool,
    discarded: Arc<AtomicBool>,
    dropped: Arc<AtomicBool>,
}

impl ByteIo for FakeMedia {
    fn size_bytes(&self) -> u64 {
        4096
    }

    fn read_at(&self, _offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        buffer.fill(0);
        Ok(())
    }

    fn write_at(&self, _offset: u64, _data: &[u8]) -> Result<(), Status> {
        Ok(())
    }

    fn fill_range(&self, offset: u64, length: u64, _: u8) -> Result<(), Status> {
        byteio::validate_range(self.size_bytes(), offset, length)
    }

    fn flush(&self) -> Result<(), Status> {
        Ok(())
    }
}

impl DiskCallbacks for FakeMedia {
    fn cache_busy(&self) -> bool {
        self.busy
    }

    fn discard_pending(&self) {
        self.discarded.store(true, Ordering::SeqCst);
    }
}

impl Media for FakeMedia {}

impl Drop for FakeMedia {
    fn drop(&mut self) {
        self.dropped.store(true, Ordering::SeqCst);
    }
}

fn syncing_network_runtime(busy: bool) -> (DiskRuntime, Arc<AtomicBool>, Arc<AtomicBool>) {
    let discarded = Arc::new(AtomicBool::new(false));
    let dropped = Arc::new(AtomicBool::new(false));
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "zydn://127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        true,
        false,
        false,
        false,
    );
    runtime.restore_media(Arc::new(FakeMedia {
        busy,
        discarded: Arc::clone(&discarded),
        dropped: Arc::clone(&dropped),
    }));
    runtime.set_syncing();
    (runtime, discarded, dropped)
}

#[test]
fn finalize_keeps_a_busy_media_syncing() {
    let (runtime, _discarded, dropped) = syncing_network_runtime(true);
    let mut store = DiskRuntimeStore::default();
    store.insert_runtime(runtime);

    assert!(!finalize_syncing_runtimes(&mut store));
    let runtime = store.find_runtime("disk-1").expect("runtime");
    assert!(runtime.is_syncing());
    assert!(runtime.held_media().is_some());
    assert!(!dropped.load(Ordering::SeqCst));
}

#[test]
fn finalize_unmounts_a_drained_media() {
    let (runtime, _discarded, dropped) = syncing_network_runtime(false);
    let mut store = DiskRuntimeStore::default();
    store.insert_runtime(runtime);

    assert!(finalize_syncing_runtimes(&mut store));
    let runtime = store.find_runtime("disk-1").expect("runtime");
    assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    assert!(runtime.held_media().is_none());
    assert!(dropped.load(Ordering::SeqCst));
}

#[test]
fn stop_discards_the_parked_media_and_unmounts() {
    let (runtime, discarded, dropped) = syncing_network_runtime(true);
    let mut store = DiskRuntimeStore::default();
    store.insert_runtime(runtime);

    stop_disk_sync_in_store(&mut store, "disk-1").expect("stop");
    let runtime = store.find_runtime("disk-1").expect("runtime");
    assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    assert!(runtime.held_media().is_none());
    assert!(discarded.load(Ordering::SeqCst));
    assert!(dropped.load(Ordering::SeqCst));
}

#[test]
fn stop_rejects_a_disk_that_is_not_syncing() {
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "zydn://127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        true,
        false,
        false,
        false,
    );
    runtime.set_unmounted();
    let mut store = DiskRuntimeStore::default();
    store.insert_runtime(runtime);

    let error = stop_disk_sync_in_store(&mut store, "disk-1").expect_err("not syncing");
    assert_eq!(error.code, "disk-not-syncing");
}

#[test]
fn initial_auto_mount_runs_only_once_per_app_lifetime() {
    let state = crate::state::client_state::ClientState::default();
    assert!(state.claim_initial_auto_mount());
    assert!(!state.claim_initial_auto_mount());
}

#[test]
fn auto_mount_skips_a_disk_that_manual_mount_already_mounted() {
    let backend = SessionSlot::default();
    let network_client = Mutex::new(NetworkClientState::default());
    let mut store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        true,
        "zydn://127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime.set_mounted(7);
    store.insert_runtime(runtime);

    let mut catalog = crate::state::disk_catalog::DiskCatalogState::default();
    catalog.replace_runtime_store(store);
    let catalog = Mutex::new(catalog);
    let outcome = try_auto_mount(
        &backend,
        &ImgHost::empty(),
        &catalog,
        &network_client,
        "disk-1",
    );
    assert!(matches!(outcome, AutoMountOutcome::Skipped));
    assert_eq!(
        catalog
            .lock()
            .unwrap()
            .runtime_store()
            .find_runtime("disk-1")
            .expect("runtime")
            .status(),
        &DiskRuntimeStatus::Mounted { device_id: 7 }
    );
}

#[test]
fn auto_mount_skips_a_disk_that_disables_auto_mount() {
    let backend = SessionSlot::default();
    let network_client = Mutex::new(NetworkClientState::default());
    let mut store = DiskRuntimeStore::default();
    let mut runtime = DiskRuntime::new_network(
        "disk-1".to_string(),
        "network-disk".to_string(),
        false,
        "zydn://127.0.0.1:9001".to_string(),
        "A1b2C3d4E5f6G7h8".to_string(),
        "claim-1".to_string(),
        4096,
        false,
        false,
        false,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    store.insert_runtime(runtime);

    let mut catalog = crate::state::disk_catalog::DiskCatalogState::default();
    catalog.replace_runtime_store(store);
    let catalog = Mutex::new(catalog);
    let outcome = try_auto_mount(
        &backend,
        &ImgHost::empty(),
        &catalog,
        &network_client,
        "disk-1",
    );
    assert!(matches!(outcome, AutoMountOutcome::Skipped));
}

// The stateful entries below exercise the exact domain helpers through their
// store-level implementation; the stateful wrappers add locking and persistence.

fn update_disk_in_test(
    runtime_store: &mut DiskRuntimeStore,
    request: UpdateDiskRequest,
) -> Result<super::UpdatedDiskState, crate::api_error::ApiError> {
    super::update::update_disk_in_store(runtime_store, request)
}

fn create_file_disk_in_test(
    runtime_store: &mut DiskRuntimeStore,
    img_host: &ImgHost,
    request: CreateFileDiskRequest,
) -> Result<String, crate::api_error::ApiError> {
    super::create::create_file_disk_in_store(runtime_store, img_host, request)
}

fn create_new_file_disk_in_test(
    runtime_store: &mut DiskRuntimeStore,
    img_host: &ImgHost,
    request: CreateNewFileDiskRequest,
) -> Result<String, crate::api_error::ApiError> {
    super::create::create_new_file_disk_in_store(runtime_store, img_host, request)
}

fn unique_test_file_path(file_name: &str) -> PathBuf {
    let unique = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system time should be valid")
        .as_nanos();
    std::env::temp_dir().join(format!("{}_{}", unique, file_name))
}

#[test]
fn img_host_lists_builtin_raw_format() {
    let img_host = ImgHost::empty();
    let formats = img_host.formats();

    assert_eq!(formats.len(), 1);
    assert_eq!(formats[0].name, "raw");
    assert_eq!(formats[0].extensions, vec![".img", ".raw"]);
    assert_eq!(formats[0].source, img_host::FormatSource::Builtin);
    assert!(img_host.load_errors().is_empty());
}

#[test]
fn img_host_skips_bad_plugin_and_keeps_raw_available() {
    let directory = unique_test_directory("img_host_bad_plugin");
    fs::create_dir_all(&directory).expect("temp dir should be created");
    fs::write(directory.join("yumedisk-img.broken.dll"), b"not a plugin")
        .expect("bad plugin should be written");

    let img_host = ImgHost::load_from_dir(&directory);
    let formats = img_host.formats();

    assert_eq!(formats.len(), 1);
    assert_eq!(formats[0].name, "raw");
    assert_eq!(img_host.load_errors().len(), 1);
    assert_eq!(
        img_host.load_errors()[0].plugin_file,
        "yumedisk-img.broken.dll"
    );

    let mut runtime_store = DiskRuntimeStore::default();
    let existing_vdi = directory.join("existing.vdi");
    fs::write(&existing_vdi, vec![0u8; 4096]).expect("temp file should be written");
    let error = create_file_disk_in_test(
        &mut runtime_store,
        &img_host,
        CreateFileDiskRequest {
            disk_name: "broken-vdi".to_string(),
            file_path: existing_vdi.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
        },
    )
    .expect_err("unknown extension should not fall back to raw");

    assert_eq!(error.code, "file-format-not-found");
    let detail = error
        .detail
        .expect("detail should describe plugin load failure");
    assert!(
        detail.contains("yumedisk-img.broken.dll"),
        "detail: {detail}"
    );

    let _ = fs::remove_dir_all(directory);
}

#[test]
fn create_file_disk_rejects_missing_file() {
    let mut runtime_store = DiskRuntimeStore::default();
    let missing_path = unique_test_file_path("create_file_disk_missing.img");

    let error = create_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateFileDiskRequest {
            disk_name: "missing".to_string(),
            file_path: missing_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
        },
    )
    .expect_err("missing file must fail instead of registering capacity 0");

    assert_eq!(error.code, "invalid-file-path");
    assert!(runtime_store.snapshots().is_empty());
}

#[test]
fn create_file_disk_rejects_empty_raw_file() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_file_disk_empty.img");
    fs::write(&file_path, []).expect("empty file should be created");

    let error = create_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateFileDiskRequest {
            disk_name: "empty".to_string(),
            file_path: file_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
        },
    )
    .expect_err("empty raw file must fail");

    assert_eq!(error.code, "raw-file-no-usable-capacity");
    assert!(runtime_store.snapshots().is_empty());

    let _ = fs::remove_file(file_path);
}

#[test]
fn create_file_disk_records_raw_capacity_and_read_only() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_file_disk_capacity.raw");
    fs::write(&file_path, vec![0u8; 8192]).expect("raw file should be created");

    let local_disk_id = create_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateFileDiskRequest {
            disk_name: "raw".to_string(),
            file_path: file_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
        },
    )
    .expect("raw file disk should be created");

    let runtime = runtime_store
        .find_runtime(&local_disk_id)
        .expect("runtime should exist");
    assert_eq!(runtime.capacity_bytes(), 8192);
    assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    assert!(!runtime.source_read_only());

    let _ = fs::remove_file(file_path);
}

#[test]
fn create_new_file_disk_rejects_unloaded_format() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_new_file_disk_unloaded.vdi");

    let error = create_new_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateNewFileDiskRequest {
            disk_name: "vdi".to_string(),
            file_path: file_path.display().to_string(),
            capacity_mib: 1,
            file_format: "vdi".to_string(),
            auto_mount: false,
        },
    )
    .expect_err("unloaded format must be rejected");

    assert_eq!(error.code, "file-format-not-found");
    assert!(!file_path.exists());
    assert!(runtime_store.snapshots().is_empty());
}

#[test]
fn create_new_file_disk_rejects_extension_mismatch() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_new_file_disk_mismatch.vdi");

    let error = create_new_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateNewFileDiskRequest {
            disk_name: "raw-mismatch".to_string(),
            file_path: file_path.display().to_string(),
            capacity_mib: 1,
            file_format: "raw".to_string(),
            auto_mount: false,
        },
    )
    .expect_err("raw format must reject a .vdi path");

    assert_eq!(error.code, "file-format-mismatch");
    assert!(!file_path.exists());
    assert!(runtime_store.snapshots().is_empty());
}

#[test]
fn create_new_file_disk_creates_raw_file_and_runtime() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_new_file_disk_raw.img");

    let local_disk_id = create_new_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateNewFileDiskRequest {
            disk_name: "raw-new".to_string(),
            file_path: file_path.display().to_string(),
            capacity_mib: 1,
            file_format: "raw".to_string(),
            auto_mount: false,
        },
    )
    .expect("raw file disk should be created");

    let metadata = fs::metadata(&file_path).expect("raw file should exist");
    assert_eq!(metadata.len(), 1024 * 1024);
    let runtime = runtime_store
        .find_runtime(&local_disk_id)
        .expect("runtime should exist");
    assert_eq!(runtime.capacity_bytes(), 1024 * 1024);
    assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);

    let _ = fs::remove_file(file_path);
}

#[test]
fn create_new_file_disk_accepts_extensionless_raw_path() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_new_file_disk_extensionless");

    let local_disk_id = create_new_file_disk_in_test(
        &mut runtime_store,
        &ImgHost::empty(),
        CreateNewFileDiskRequest {
            disk_name: "raw-no-ext".to_string(),
            file_path: file_path.display().to_string(),
            capacity_mib: 1,
            file_format: "raw".to_string(),
            auto_mount: false,
        },
    )
    .expect("extensionless path should match raw");

    assert!(file_path.is_file());
    assert!(runtime_store.find_runtime(&local_disk_id).is_some());

    let _ = fs::remove_file(file_path);
}

#[test]
fn create_and_add_vdi_file_round_trip_when_plugin_is_available() {
    let Some(img_host) = load_profile_plugin_host() else {
        return;
    };
    let file_path = unique_test_file_path("create_vdi_plugin_round_trip.vdi");

    let mut runtime_store = DiskRuntimeStore::default();
    let local_disk_id = create_new_file_disk_in_test(
        &mut runtime_store,
        &img_host,
        CreateNewFileDiskRequest {
            disk_name: "vdi-new".to_string(),
            file_path: file_path.display().to_string(),
            capacity_mib: 4,
            file_format: "vdi".to_string(),
            auto_mount: false,
        },
    )
    .expect("vdi creation should succeed");
    assert!(file_path.is_file());
    let runtime = runtime_store
        .find_runtime(&local_disk_id)
        .expect("runtime should exist");
    assert_eq!(runtime.capacity_bytes(), 4 * 1024 * 1024);
    assert_eq!(runtime.status(), &DiskRuntimeStatus::Unmounted);
    let list_item =
        map_home_disk_list_item_snapshot(runtime.snapshot(), &HashMap::new(), &img_host);
    assert_eq!(list_item.file_format.as_deref(), Some("vdi"));

    let mut add_store = DiskRuntimeStore::default();
    let added_id = create_file_disk_in_test(
        &mut add_store,
        &img_host,
        CreateFileDiskRequest {
            disk_name: "vdi-existing".to_string(),
            file_path: file_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
        },
    )
    .expect("existing vdi should be added");
    assert_eq!(
        add_store
            .find_runtime(&added_id)
            .expect("runtime should exist")
            .capacity_bytes(),
        4 * 1024 * 1024
    );

    let mismatch_path = unique_test_file_path("create_vdi_plugin_mismatch.img");
    let mismatch = create_new_file_disk_in_test(
        &mut runtime_store,
        &img_host,
        CreateNewFileDiskRequest {
            disk_name: "vdi-mismatch".to_string(),
            file_path: mismatch_path.display().to_string(),
            capacity_mib: 1,
            file_format: "vdi".to_string(),
            auto_mount: false,
        },
    )
    .expect_err("vdi format must reject an .img path");
    assert_eq!(mismatch.code, "file-format-mismatch");
    assert!(!mismatch_path.exists());

    let _ = fs::remove_file(file_path);
}

fn load_profile_plugin_host() -> Option<ImgHost> {
    let exe = std::env::current_exe().ok()?;
    for ancestor in exe.ancestors().skip(1) {
        if !ancestor.join("yumedisk-img.vdi.dll").is_file() {
            continue;
        }
        let img_host = ImgHost::load_from_dir(ancestor);
        if img_host.formats().iter().any(|format| format.name == "vdi") {
            return Some(img_host);
        }
    }
    None
}

fn unique_test_directory(prefix: &str) -> PathBuf {
    let unique = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system time should be valid")
        .as_nanos();
    std::env::temp_dir().join(format!("{}_{}_{}", prefix, std::process::id(), unique))
}

#[test]
fn pending_file_stays_reserved_until_commit() {
    let path = unique_test_file_path("pending.img");
    std::fs::write(&path, vec![0u8; 4096]).unwrap();
    let mut catalog = crate::state::disk_catalog::DiskCatalogState::default();
    let img = ImgHost::empty();
    let add = |store: &mut DiskRuntimeStore| {
        super::create::create_file_disk_in_store(
            store,
            &img,
            CreateFileDiskRequest {
                disk_name: "disk".into(),
                file_path: path.display().to_string(),
                auto_mount: false,
                configured_read_only: false,
            },
        )
    };
    let id = add(catalog.runtime_store_mut()).unwrap();
    let removed = catalog.remove_runtime(&id).unwrap();
    let deletion = catalog.stage_pending_deletion(removed);
    assert!(catalog.runtime_store().snapshots().is_empty());
    assert_eq!(
        add(catalog.runtime_store_mut()).unwrap_err().code,
        "file-disk-duplicate"
    );
    drop(catalog.take_pending_deletion(&deletion).unwrap());
    add(catalog.runtime_store_mut()).unwrap();
    std::fs::remove_file(path).unwrap();
}

#[test]
fn raw_publish_never_replaces_a_concurrently_created_file() {
    let target = unique_test_file_path("existing.img");
    let mut file = crate::pending_file::PendingFile::create(&target).unwrap();
    file.file().set_len(4096).unwrap();
    fs::write(&target, b"unrelated").unwrap();
    assert!(file.publish_new(&target).is_err());
    assert_eq!(fs::read(&target).unwrap(), b"unrelated");
    fs::remove_file(target).unwrap();
}

#[test]
fn profile_update_does_not_wait_for_another_negotiation() {
    let profile = std::sync::Mutex::new(());
    let guard = super::mount::try_profile_update(&profile, "disk-1").unwrap();
    assert_eq!(
        super::mount::try_profile_update(&profile, "disk-1")
            .unwrap_err()
            .code,
        "disk-busy"
    );
    drop(guard);
    assert!(super::mount::try_profile_update(&profile, "disk-1").is_ok());
}
