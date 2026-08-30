use serde::Deserialize;
use serde::Serialize;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ManagedDiskSnapshotDto {
    pub target_id: u32,
    pub disk_size_bytes: u64,
    pub sector_size: u32,
    pub read_only: bool,
    pub lifecycle_text: String,
    pub online: bool,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct QueryManagedDisksResponse {
    pub disks: Vec<ManagedDiskSnapshotDto>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RuntimeRescanStateResponse {
    pub running: bool,
    pub last_completed_run_id: u64,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RuntimeRescanStartResponse {
    pub run_id: u64,
    pub started: bool,
    pub running: bool,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum RequestedMemoryMediaKindDto {
    Auto,
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateMemoryDiskRequestDto {
    pub disk_name: String,
    #[serde(rename = "capacityMiB")]
    pub capacity_mib: u64,
    pub requested_memory_kind: RequestedMemoryMediaKindDto,
    pub auto_mount: bool,
    #[serde(default)]
    pub read_split_bytes: u32,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateFileDiskRequestDto {
    pub disk_name: String,
    pub file_path: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
    #[serde(default)]
    pub read_split_bytes: u32,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum CreateFileFormatDto {
    Raw,
    Vmdk,
    Vhd,
    Vhdx,
    Vdi,
    Qcow2,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateNewFileDiskRequestDto {
    pub disk_name: String,
    pub file_path: String,
    #[serde(rename = "capacityMiB")]
    pub capacity_mib: u64,
    pub file_format: CreateFileFormatDto,
    pub auto_mount: bool,
    #[serde(default)]
    pub read_split_bytes: u32,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateMemoryDiskResponse {
    pub local_disk_id: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct PickRawFilePathResponse {
    pub file_path: Option<String>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateFileDiskResponse {
    pub local_disk_id: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct MountDiskRequestDto {
    pub local_disk_id: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct MountDiskResponse {
    pub target_id: u32,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EjectDiskRequestDto {
    pub local_disk_id: String,
    #[serde(default)]
    pub allow_cache_busy: bool,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct DeleteDiskRequestDto {
    pub local_disk_id: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct UndoDeleteDiskRequestDto {
    pub deletion_id: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CommitDeletedDiskRequestDto {
    pub deletion_id: String,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct UpdateDiskRequestDto {
    pub local_disk_id: String,
    pub disk_name: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
    #[serde(default)]
    pub read_split_bytes: Option<u32>,
    #[serde(default)]
    pub cache_enabled: Option<bool>,
    #[serde(default)]
    pub compression_enabled: Option<bool>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DeleteDiskResponse {
    pub deletion_id: String,
    pub undo_available: bool,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum MemoryMediaKindDto {
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum FileMediaKindDto {
    RawFile,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum DiskStatusDto {
    Unmounted,
    Mounted,
    Invalid,
}

#[derive(Debug, Clone, Serialize)]
#[serde(tag = "kind", rename_all = "camelCase")]
pub enum HomeDiskMediaDto {
    Memory {
        #[serde(rename = "memoryKind")]
        memory_kind: MemoryMediaKindDto,
        #[serde(rename = "capacityBytes")]
        capacity_bytes: u64,
    },
    File {
        #[serde(rename = "fileKind")]
        file_kind: FileMediaKindDto,
        #[serde(rename = "filePath")]
        file_path: String,
        #[serde(rename = "capacityBytes")]
        capacity_bytes: u64,
    },
    Network {
        #[serde(rename = "serverUrl")]
        server_url: String,
        #[serde(rename = "remoteDiskId")]
        remote_disk_id: String,
        #[serde(rename = "capacityBytes")]
        capacity_bytes: u64,
        #[serde(rename = "cacheEnabled")]
        cache_enabled: bool,
        #[serde(rename = "compressionEnabled")]
        compression_enabled: bool,
    },
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct HomeDiskListItemDto {
    pub local_disk_id: String,
    pub disk_name: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
    pub source_read_only: bool,
    pub cache_busy: bool,
    pub status: DiskStatusDto,
    pub invalid_reason: Option<String>,
    pub online: bool,
    pub reconnecting: bool,
    pub target_id: Option<u32>,
    pub lifecycle_text: String,
    pub media: HomeDiskMediaDto,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct QueryHomeDiskListResponse {
    pub disks: Vec<HomeDiskListItemDto>,
    pub auto_mount_count: u32,
}
