use crate::disk;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::MemoryMediaKind;

use super::dto::DiskStatusDto;
use super::dto::FileFormatDto;
use super::dto::HomeDiskListItemDto;
use super::dto::HomeDiskMediaDto;
use super::dto::MemoryDiskCreatePolicyDto;
use super::dto::MemoryMediaKindDto;
use super::dto::QueryHomeDiskListResponse;
use super::dto::RequestedMemoryMediaKindDto;

fn map_home_disk_media_dto(
    media: DiskMediaConfig,
    file_format: Option<String>,
) -> HomeDiskMediaDto {
    match media {
        DiskMediaConfig::Memory {
            memory_kind,
            capacity_bytes,
        } => HomeDiskMediaDto::Memory {
            memory_kind: map_memory_media_kind_dto(memory_kind),
            capacity_bytes,
        },
        DiskMediaConfig::File {
            file_path,
            capacity_bytes,
        } => HomeDiskMediaDto::File {
            file_path,
            file_format,
            capacity_bytes,
        },
        DiskMediaConfig::Network {
            server_url,
            remote_disk_id,
            capacity_bytes,
            cache_enabled,
            compression_enabled,
            ..
        } => HomeDiskMediaDto::Network {
            server_url,
            remote_disk_id,
            capacity_bytes,
            cache_enabled,
            compression_enabled,
        },
    }
}

fn map_memory_media_kind_dto(kind: MemoryMediaKind) -> MemoryMediaKindDto {
    match kind {
        MemoryMediaKind::DenseMem => MemoryMediaKindDto::DenseMem,
        MemoryMediaKind::SparseMem => MemoryMediaKindDto::SparseMem,
    }
}

fn map_home_disk_list_item_dto(
    snapshot: disk::HomeDiskListItemSnapshot,
) -> HomeDiskListItemDto {
    HomeDiskListItemDto {
        local_disk_id: snapshot.local_disk_id,
        disk_name: snapshot.disk_name,
        auto_mount: snapshot.auto_mount,
        configured_read_only: snapshot.configured_read_only,
        source_read_only: snapshot.source_read_only,
        cache_busy: snapshot.cache_busy,
        unflushed_writes: snapshot.unflushed_writes,
        status: match snapshot.status {
            DiskRuntimeStatus::Unmounted => DiskStatusDto::Unmounted,
            DiskRuntimeStatus::Mounted { .. } => DiskStatusDto::Mounted,
            DiskRuntimeStatus::Syncing => DiskStatusDto::Syncing,
            DiskRuntimeStatus::Invalid { .. } => DiskStatusDto::Invalid,
        },
        invalid_reason: snapshot.invalid_reason,
        reconnecting: snapshot.reconnecting,
        media: map_home_disk_media_dto(snapshot.media, snapshot.file_format),
    }
}

pub(super) fn map_requested_memory_media_kind(
    requested_kind: RequestedMemoryMediaKindDto,
) -> disk::RequestedMemoryMediaKind {
    match requested_kind {
        RequestedMemoryMediaKindDto::Auto => disk::RequestedMemoryMediaKind::Auto,
        RequestedMemoryMediaKindDto::DenseMem => disk::RequestedMemoryMediaKind::DenseMem,
        RequestedMemoryMediaKindDto::SparseMem => disk::RequestedMemoryMediaKind::SparseMem,
    }
}

pub(super) fn map_memory_disk_create_policy(
    policy: disk::MemoryCreatePolicy,
) -> MemoryDiskCreatePolicyDto {
    MemoryDiskCreatePolicyDto {
        resolved_memory_kind: map_memory_media_kind_dto(policy.resolved_memory_kind),
        dense_warning: policy.dense_warning,
        max_dense_memory_bytes: policy.max_dense_memory_bytes,
    }
}

pub(super) fn map_file_format_info(format: img_host::FormatInfo) -> FileFormatDto {
    FileFormatDto {
        name: format.name,
        extensions: format.extensions,
        source: format.source.as_str().to_string(),
        plugin_file: format.plugin_file,
    }
}

pub(super) fn build_home_disk_list_response(
    snapshot: disk::HomeDiskListSnapshot,
) -> QueryHomeDiskListResponse {
    let mounted_count = snapshot
        .disks
        .iter()
        .filter(|disk| matches!(&disk.status, DiskRuntimeStatus::Mounted { .. }))
        .count() as u32;
    let max_disk_count = snapshot.max_disk_count;
    let disks = snapshot
        .disks
        .into_iter()
        .map(map_home_disk_list_item_dto)
        .collect();

    QueryHomeDiskListResponse {
        disks,
        mounted_count,
        max_disk_count,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn home_disk_list_response_uses_runtime_max_disk_count() {
        let response = build_home_disk_list_response(disk::HomeDiskListSnapshot {
            disks: Vec::new(),
            max_disk_count: 16,
        });

        assert_eq!(response.max_disk_count, 16);
    }
}

#[cfg(test)]
mod file_format_tests {
    use crate::disk::HomeDiskListItemSnapshot;
    use crate::disk::HomeDiskListSnapshot;
    use crate::state::disk_runtime::DiskMediaConfig;
    use crate::state::disk_runtime::DiskRuntimeStatus;

    use super::build_home_disk_list_response;

    fn file_snapshot(
        local_disk_id: &str,
        file_format: Option<&str>,
    ) -> HomeDiskListItemSnapshot {
        HomeDiskListItemSnapshot {
            local_disk_id: local_disk_id.to_string(),
            disk_name: "file-disk".to_string(),
            auto_mount: false,
            configured_read_only: false,
            source_read_only: false,
            cache_busy: false,
            unflushed_writes: false,
            status: DiskRuntimeStatus::Unmounted,
            invalid_reason: None,
            reconnecting: false,
            media: DiskMediaConfig::File {
                file_path: "C:\\images\\disk.vdi".to_string(),
                capacity_bytes: 4096,
            },
            file_format: file_format.map(ToString::to_string),
        }
    }

    #[test]
    fn file_media_dto_serializes_known_and_unknown_format() {
        let response = build_home_disk_list_response(HomeDiskListSnapshot {
            disks: vec![
                file_snapshot("disk-1", Some("vdi")),
                file_snapshot("disk-2", None),
            ],
            max_disk_count: 16,
        });
        let value = serde_json::to_value(&response).expect("response should serialize");

        assert_eq!(value["disks"][0]["media"]["fileFormat"], "vdi");
        assert!(value["disks"][1]["media"]["fileFormat"].is_null());
        assert_eq!(
            value["disks"][0]["media"]["filePath"],
            "C:\\images\\disk.vdi"
        );
    }
}
