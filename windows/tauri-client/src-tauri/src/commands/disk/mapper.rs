use crate::disk;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::MemoryMediaKind;

use super::dto::CreateFileFormatDto;
use super::dto::DiskStatusDto;
use super::dto::HomeDiskListItemDto;
use super::dto::HomeDiskMediaDto;
use super::dto::MemoryDiskCreatePolicyDto;
use super::dto::MemoryMediaKindDto;
use super::dto::QueryHomeDiskListResponse;
use super::dto::RequestedMemoryMediaKindDto;

fn map_home_disk_media_dto(media: DiskMediaConfig) -> HomeDiskMediaDto {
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
        media: map_home_disk_media_dto(snapshot.media),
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

pub(super) fn map_create_file_format(
    file_format: CreateFileFormatDto,
) -> disk::CreateFileFormat {
    match file_format {
        CreateFileFormatDto::Raw => disk::CreateFileFormat::Raw,
        CreateFileFormatDto::Vmdk => disk::CreateFileFormat::Vmdk,
        CreateFileFormatDto::Vhd => disk::CreateFileFormat::Vhd,
        CreateFileFormatDto::Vhdx => disk::CreateFileFormat::Vhdx,
        CreateFileFormatDto::Vdi => disk::CreateFileFormat::Vdi,
        CreateFileFormatDto::Qcow2 => disk::CreateFileFormat::Qcow2,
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
    let disks = snapshot
        .disks
        .into_iter()
        .map(map_home_disk_list_item_dto)
        .collect();

    QueryHomeDiskListResponse {
        disks,
        mounted_count,
        max_disk_count: backend_rust::YUMEDISK_MAX_DISKS,
    }
}
