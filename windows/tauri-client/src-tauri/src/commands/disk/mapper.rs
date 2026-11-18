use crate::backend::disk_service;
use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::FileMediaKind;
use crate::state::disk_runtime::MemoryMediaKind;

use super::dto::CreateFileFormatDto;
use super::dto::DiskStatusDto;
use super::dto::FileMediaKindDto;
use super::dto::HomeDiskListItemDto;
use super::dto::HomeDiskMediaDto;
use super::dto::ManagedDiskSnapshotDto;
use super::dto::MemoryMediaKindDto;
use super::dto::QueryHomeDiskListResponse;
use super::dto::RequestedMemoryMediaKindDto;

pub(super) fn map_managed_disk_snapshot_dto(
    snapshot: backend_rust::ManagedDiskSnapshot,
) -> ManagedDiskSnapshotDto {
    ManagedDiskSnapshotDto {
        target_id: snapshot.target_id,
        disk_size_bytes: snapshot.disk_size_bytes,
        sector_size: snapshot.sector_size,
        read_only: snapshot.read_only,
        lifecycle_text: snapshot.lifecycle_text,
        online: snapshot.online,
    }
}

fn map_home_disk_media_dto(media: DiskMediaConfig) -> HomeDiskMediaDto {
    match media {
        DiskMediaConfig::Memory {
            memory_kind,
            capacity_bytes,
        } => HomeDiskMediaDto::Memory {
            memory_kind: match memory_kind {
                MemoryMediaKind::DenseMem => MemoryMediaKindDto::DenseMem,
                MemoryMediaKind::SparseMem => MemoryMediaKindDto::SparseMem,
            },
            capacity_bytes,
        },
        DiskMediaConfig::File {
            file_kind,
            file_path,
            capacity_bytes,
        } => HomeDiskMediaDto::File {
            file_kind: match file_kind {
                FileMediaKind::RawFile => FileMediaKindDto::RawFile,
            },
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

fn map_home_disk_list_item_dto(
    snapshot: disk_service::HomeDiskListItemSnapshot,
) -> HomeDiskListItemDto {
    HomeDiskListItemDto {
        local_disk_id: snapshot.local_disk_id,
        disk_name: snapshot.disk_name,
        auto_mount: snapshot.auto_mount,
        configured_read_only: snapshot.configured_read_only,
        source_read_only: snapshot.source_read_only,
        cache_busy: snapshot.cache_busy,
        status: match snapshot.status {
            DiskRuntimeStatus::Unmounted => DiskStatusDto::Unmounted,
            DiskRuntimeStatus::Mounted { .. } => DiskStatusDto::Mounted,
            DiskRuntimeStatus::Syncing => DiskStatusDto::Syncing,
            DiskRuntimeStatus::Invalid { .. } => DiskStatusDto::Invalid,
        },
        invalid_reason: snapshot.invalid_reason,
        online: snapshot.online,
        reconnecting: snapshot.reconnecting,
        target_id: snapshot.target_id,
        lifecycle_text: snapshot.lifecycle_text,
        media: map_home_disk_media_dto(snapshot.media),
    }
}

pub(super) fn map_requested_memory_media_kind(
    requested_kind: RequestedMemoryMediaKindDto,
) -> disk_service::RequestedMemoryMediaKind {
    match requested_kind {
        RequestedMemoryMediaKindDto::Auto => disk_service::RequestedMemoryMediaKind::Auto,
        RequestedMemoryMediaKindDto::DenseMem => disk_service::RequestedMemoryMediaKind::DenseMem,
        RequestedMemoryMediaKindDto::SparseMem => disk_service::RequestedMemoryMediaKind::SparseMem,
    }
}

pub(super) fn map_create_file_format(
    file_format: CreateFileFormatDto,
) -> disk_service::CreateFileFormat {
    match file_format {
        CreateFileFormatDto::Raw => disk_service::CreateFileFormat::Raw,
        CreateFileFormatDto::Vmdk => disk_service::CreateFileFormat::Vmdk,
        CreateFileFormatDto::Vhd => disk_service::CreateFileFormat::Vhd,
        CreateFileFormatDto::Vhdx => disk_service::CreateFileFormat::Vhdx,
        CreateFileFormatDto::Vdi => disk_service::CreateFileFormat::Vdi,
        CreateFileFormatDto::Qcow2 => disk_service::CreateFileFormat::Qcow2,
    }
}

pub(super) fn build_home_disk_list_response(
    snapshot: disk_service::HomeDiskListSnapshot,
) -> QueryHomeDiskListResponse {
    let auto_mount_count = snapshot.disks.iter().filter(|disk| disk.auto_mount).count() as u32;
    let disks = snapshot
        .disks
        .into_iter()
        .map(map_home_disk_list_item_dto)
        .collect();

    QueryHomeDiskListResponse {
        disks,
        auto_mount_count,
    }
}
