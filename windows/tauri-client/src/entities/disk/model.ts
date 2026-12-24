export type MemoryMediaKind = "denseMem" | "sparseMem";
export type CreateFileFormat = "raw" | "vmdk" | "vhd" | "vhdx" | "vdi" | "qcow2";
export type MemoryCreateKind = "auto" | MemoryMediaKind;
export type DiskStatus = "unmounted" | "mounted" | "syncing" | "invalid";

export type HomeDiskMedia =
  | {
      kind: "memory";
      memoryKind: MemoryMediaKind;
      capacityBytes: number;
    }
  | {
      kind: "file";
      filePath: string;
      capacityBytes: number;
    }
  | {
      kind: "network";
      serverUrl: string;
      remoteDiskId: string;
      capacityBytes: number;
      cacheEnabled: boolean;
      compressionEnabled: boolean;
    };

export interface HomeDiskListItem {
  localDiskId: string;
  diskName: string;
  autoMount: boolean;
  configuredReadOnly: boolean;
  sourceReadOnly: boolean;
  cacheBusy: boolean;
  unflushedWrites: boolean;
  status: DiskStatus;
  invalidReason: string | null;
  online: boolean;
  reconnecting: boolean;
  deviceId: number | null;
  lifecycleText: string;
  media: HomeDiskMedia;
}

export interface HomeDiskListSnapshot {
  disks: HomeDiskListItem[];
  mountedCount: number;
  maxDiskCount: number;
}

// query_backend_defaults 返回的后端默认值；前端当前只消费稠密盘自动选择上限。
export interface BackendDefaultsSnapshot {
  maxDenseMemoryBytes: number;
}

export interface RetryInvalidNetworkDisksResponse {
  accepted: boolean;
  requestedCount: number;
}

export interface CreateMemoryDiskRequest {
  diskName: string;
  capacityMiB: number;
  requestedMemoryKind: MemoryCreateKind;
  autoMount: boolean;
}

export interface CreateMemoryDiskResponse {
  localDiskId: string;
}

export interface CreateFileDiskRequest {
  diskName: string;
  filePath: string;
  autoMount: boolean;
  configuredReadOnly: boolean;
}

export interface CreateFileDiskResponse {
  localDiskId: string;
}

export interface CreateNewFileDiskRequest {
  diskName: string;
  filePath: string;
  capacityMiB: number;
  fileFormat: CreateFileFormat;
  autoMount: boolean;
}

export interface CreateNewFileDiskResponse {
  localDiskId: string;
}

export interface MountDiskRequest {
  localDiskId: string;
}

export interface MountDiskResponse {
  deviceId: number;
}

export interface EjectDiskRequest {
  localDiskId: string;
  allowCacheBusy: boolean;
}

export interface StopDiskSyncRequest {
  localDiskId: string;
}

export interface DeleteDiskRequest {
  localDiskId: string;
}

export interface DeleteDiskResponse {
  deletionId: string;
  undoAvailable: boolean;
}

export interface UndoDeleteDiskRequest {
  deletionId: string;
}

export interface CommitDeletedDiskRequest {
  deletionId: string;
}

export interface UpdateDiskRequest {
  localDiskId: string;
  diskName: string;
  autoMount: boolean;
  configuredReadOnly: boolean;
  cacheEnabled?: boolean;
  compressionEnabled?: boolean;
}

export interface PickRawFilePathResponse {
  filePath: string | null;
}

export interface TestNetworkConnectionRequest {
  serverUrl: string;
}

export interface CreateNetworkDraftRequest {
  serverUrl: string;
}

export interface NetworkDraftItem {
  diskName: string;
  serverUrl: string;
  remoteDiskId: string;
  capacityBytes: number;
  readOnly: boolean;
}

export interface NetworkDraftSnapshot {
  draftId: string;
  serverUrl: string;
  items: NetworkDraftItem[];
}

export interface NetworkDraftError {
  code: string;
  message: string;
  detail: string | null;
}

export interface NetworkDraftItemError {
  remoteDiskId: string;
  error: NetworkDraftError;
}

export interface NetworkDraftSubmissionResult {
  committed: boolean;
  connectionError: NetworkDraftError | null;
  itemErrors: NetworkDraftItemError[];
}

export interface AddNetworkDraftItemRequest {
  draftId: string;
  diskName: string;
  claimCode: string;
}

export interface RemoveNetworkDraftItemRequest {
  draftId: string;
  remoteDiskId: string;
}

export interface SubmitNetworkDraftRequest {
  draftId: string;
}

export interface DisposeNetworkDraftRequest {
  draftId: string;
}
