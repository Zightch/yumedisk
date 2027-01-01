export type MemoryMediaKind = "denseMem" | "sparseMem";
export type MemoryCreateKind = "auto" | MemoryMediaKind;
export type DiskStatus = "unmounted" | "mounted" | "syncing" | "invalid";

export interface FileFormatInfo {
  name: string;
  extensions: string[];
  source: "builtin" | "plugin";
  pluginFile: string | null;
}

export interface FileFormatsResponse {
  formats: FileFormatInfo[];
}

export type HomeDiskMedia =
  | {
      kind: "memory";
      memoryKind: MemoryMediaKind;
      capacityBytes: number;
    }
  | {
      kind: "file";
      filePath: string;
      fileFormat: string | null;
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
  reconnecting: boolean;
  media: HomeDiskMedia;
}

export interface HomeDiskListSnapshot {
  disks: HomeDiskListItem[];
  mountedCount: number;
  maxDiskCount: number;
}

export interface MemoryDiskCreatePolicyRequest {
  capacityMiB: number;
  requestedMemoryKind: MemoryCreateKind;
}

export interface MemoryDiskCreatePolicySnapshot {
  resolvedMemoryKind: MemoryMediaKind;
  denseWarning: boolean;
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
  fileFormat: string;
  autoMount: boolean;
}

export interface CreateNewFileDiskResponse {
  localDiskId: string;
}

export interface MountDiskRequest {
  localDiskId: string;
  repair?: boolean;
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
