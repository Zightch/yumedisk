//! Unified disk directory request and snapshot value types.

use network_core::SessionMetadata;

use crate::state::disk_runtime::DiskMediaConfig;
use crate::state::disk_runtime::DiskRuntimeSnapshot;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::MemoryMediaKind;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HomeDiskListItemSnapshot {
    pub local_disk_id: String,
    pub disk_name: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
    pub source_read_only: bool,
    pub cache_busy: bool,
    pub unflushed_writes: bool,
    pub status: DiskRuntimeStatus,
    pub invalid_reason: Option<String>,
    pub reconnecting: bool,
    pub media: DiskMediaConfig,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HomeDiskListSnapshot {
    pub disks: Vec<HomeDiskListItemSnapshot>,
}

#[derive(Debug)]
pub struct UpdatedDiskState {
    pub previous_snapshot: DiskRuntimeSnapshot,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RequestedMemoryMediaKind {
    Auto,
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CreateMemoryDiskRequest {
    pub disk_name: String,
    pub capacity_mib: u64,
    pub requested_memory_kind: RequestedMemoryMediaKind,
    pub auto_mount: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MemoryCreatePolicy {
    pub resolved_memory_kind: MemoryMediaKind,
    pub dense_warning: bool,
    pub max_dense_memory_bytes: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CreateFileDiskRequest {
    pub disk_name: String,
    pub file_path: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CreateFileFormat {
    Raw,
    Vmdk,
    Vhd,
    Vhdx,
    Vdi,
    Qcow2,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CreateNewFileDiskRequest {
    pub disk_name: String,
    pub file_path: String,
    pub capacity_mib: u64,
    pub file_format: CreateFileFormat,
    pub auto_mount: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UpdateDiskRequest {
    pub local_disk_id: String,
    pub disk_name: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
    pub cache_enabled: Option<bool>,
    pub compression_enabled: Option<bool>,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ReconcileOutcome {
    pub changed: bool,
    pub app_session_failed: Option<String>,
}

/// 网络盘提交（草稿、导入确认）共享的运行时建立输入。
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NewNetworkRuntimeSpec {
    pub disk_name: String,
    pub server_url: String,
    pub remote_disk_id: String,
    pub auth_material: String,
    pub metadata: SessionMetadata,
}
