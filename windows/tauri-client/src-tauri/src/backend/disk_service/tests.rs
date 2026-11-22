//! Disk service tests.

use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use backend_rust::ManagedDiskSnapshot;

use super::CreateFileDiskRequest;
use super::CreateFileFormat;
use super::CreateNewFileDiskRequest;
use super::RequestedMemoryMediaKind;
use super::UpdateDiskRequest;
use super::cache_dirty;
use super::create::resolve_memory_kind;
use super::create_file_disk;
use super::create_new_file_disk;
use super::has_unflushed_writes;
use super::query::map_home_disk_list_item_snapshot;
use super::update_disk;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::MemoryMediaKind;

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
        0,
        true,
    ));

    let error = update_disk(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: true,
            read_split_bytes: None,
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
        0,
        false,
    );
    let mut snapshot = runtime.snapshot();
    snapshot.status = DiskRuntimeStatus::Mounted { target_id: 7 };
    let mut runtime_by_target = HashMap::new();
    runtime_by_target.insert(
        7,
        ManagedDiskSnapshot {
            target_id: 7,
            disk_size_bytes: 4096,
            sector_size: 512,
            read_only: false,
            cache_busy: true,
            pending_write_fragments: 0,
            lifecycle_text: "running".to_string(),
            online: true,
            ..Default::default()
        },
    );

    let item = map_home_disk_list_item_snapshot(snapshot, &runtime_by_target);

    assert!(item.cache_busy);
    assert!(item.unflushed_writes);
    assert_eq!(item.target_id, Some(7));
    assert!(item.online);
    assert_eq!(item.lifecycle_text, "running");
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
        0,
        false,
    );
    let mut snapshot = runtime.snapshot();
    snapshot.status = DiskRuntimeStatus::Mounted { target_id: 7 };
    let mut runtime_by_target = HashMap::new();
    runtime_by_target.insert(
        7,
        ManagedDiskSnapshot {
            target_id: 7,
            disk_size_bytes: 4096,
            sector_size: 512,
            read_only: false,
            cache_busy: false,
            pending_write_fragments: 3,
            lifecycle_text: "running".to_string(),
            online: true,
            ..Default::default()
        },
    );

    let item = map_home_disk_list_item_snapshot(snapshot, &runtime_by_target);

    assert!(!item.cache_busy);
    assert!(item.unflushed_writes);
}

fn write_activity_snapshot(cache_busy: bool, pending_write_fragments: u32) -> ManagedDiskSnapshot {
    ManagedDiskSnapshot {
        target_id: 7,
        disk_size_bytes: 4096,
        sector_size: 512,
        read_only: false,
        cache_busy,
        pending_write_fragments,
        lifecycle_text: "running".to_string(),
        online: true,
        ..Default::default()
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
        0,
        true,
    ));

    update_disk(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "renamed-disk".to_string(),
            auto_mount: true,
            configured_read_only: false,
            read_split_bytes: None,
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
        0,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime.set_network_options(false, false);
    runtime.set_mounted(7);
    runtime_store.insert_runtime(runtime);

    let error = update_disk(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: false,
            read_split_bytes: None,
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
        0,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime_store.insert_runtime(runtime);

    update_disk(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: false,
            read_split_bytes: None,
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
        0,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime_store.insert_runtime(runtime);

    update_disk(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: true,
            read_split_bytes: None,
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
        0,
        false,
    );
    runtime.set_network_unmounted(4096, false);
    runtime.set_mounted(7);
    runtime_store.insert_runtime(runtime);

    update_disk(
        &mut runtime_store,
        UpdateDiskRequest {
            local_disk_id: "disk-1".to_string(),
            disk_name: "network-disk".to_string(),
            auto_mount: false,
            configured_read_only: true,
            read_split_bytes: None,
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
    assert_eq!(runtime.mounted_target_id(), Some(7));
}

#[test]
fn create_file_disk_rejects_duplicate_normalized_path() {
    let mut runtime_store = DiskRuntimeStore::default();
    let file_path = unique_test_file_path("create_file_disk_duplicate.img");
    fs::write(&file_path, vec![0u8; 4096]).expect("test file should be created");

    create_file_disk(
        &mut runtime_store,
        CreateFileDiskRequest {
            disk_name: "disk-1".to_string(),
            file_path: file_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
            read_split_bytes: 0,
        },
    )
    .expect("first file disk should be created");

    let duplicate_path = file_path
        .parent()
        .expect("temp file should have parent")
        .join(".")
        .join(file_path.file_name().expect("temp file should have name"));
    let error = create_file_disk(
        &mut runtime_store,
        CreateFileDiskRequest {
            disk_name: "disk-2".to_string(),
            file_path: duplicate_path.display().to_string(),
            auto_mount: false,
            configured_read_only: false,
            read_split_bytes: 0,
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
        0,
        duplicate_path.display().to_string(),
        0,
        false,
        DiskRuntimeStatus::Invalid {
            reason: "placeholder".to_string(),
        },
        None,
    ));

    let error = create_new_file_disk(
        &mut runtime_store,
        CreateNewFileDiskRequest {
            disk_name: "new".to_string(),
            file_path: duplicate_path.display().to_string(),
            capacity_mib: 1,
            file_format: CreateFileFormat::Raw,
            auto_mount: false,
            read_split_bytes: 0,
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

fn unique_test_file_path(file_name: &str) -> PathBuf {
    let unique = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system time should be valid")
        .as_nanos();
    std::env::temp_dir().join(format!("{}_{}", unique, file_name))
}
