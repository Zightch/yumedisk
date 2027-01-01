use serde::Deserialize;
use serde::Serialize;

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum RequestedMemoryMediaKindDto {
    Auto,
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum MemoryMediaKindDto {
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ResolveMemoryDiskCreatePolicyRequestDto {
    #[serde(rename = "capacityMiB")]
    pub capacity_mib: u64,
    pub requested_memory_kind: RequestedMemoryMediaKindDto,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct MemoryDiskCreatePolicyDto {
    pub resolved_memory_kind: MemoryMediaKindDto,
    pub dense_warning: bool,
    pub max_dense_memory_bytes: u64,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateMemoryDiskRequestDto {
    pub disk_name: String,
    #[serde(rename = "capacityMiB")]
    pub capacity_mib: u64,
    pub requested_memory_kind: RequestedMemoryMediaKindDto,
    pub auto_mount: bool,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateFileDiskRequestDto {
    pub disk_name: String,
    pub file_path: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CreateNewFileDiskRequestDto {
    pub disk_name: String,
    pub file_path: String,
    #[serde(rename = "capacityMiB")]
    pub capacity_mib: u64,
    pub file_format: String,
    pub auto_mount: bool,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct FileFormatDto {
    pub name: String,
    pub extensions: Vec<String>,
    pub source: String,
    pub plugin_file: Option<String>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct QueryFileFormatsResponse {
    pub formats: Vec<FileFormatDto>,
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
    #[serde(default)]
    pub repair: bool,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct MountDiskResponse {
    pub device_id: u32,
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
pub struct StopDiskSyncRequestDto {
    pub local_disk_id: String,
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
    pub cache_enabled: Option<bool>,
    #[serde(default)]
    pub compression_enabled: Option<bool>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DeleteDiskResponse {
    pub deletion_id: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum DiskStatusDto {
    Unmounted,
    Mounted,
    Syncing,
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
        #[serde(rename = "filePath")]
        file_path: String,
        #[serde(rename = "fileFormat")]
        file_format: Option<String>,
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
    pub unflushed_writes: bool,
    pub status: DiskStatusDto,
    pub invalid_reason: Option<String>,
    pub reconnecting: bool,
    pub media: HomeDiskMediaDto,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct QueryHomeDiskListResponse {
    pub disks: Vec<HomeDiskListItemDto>,
    pub mounted_count: u32,
    pub max_disk_count: u32,
}
