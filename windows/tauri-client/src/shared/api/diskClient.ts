import { invoke } from "@tauri-apps/api/core";
import type {
  MemoryDiskCreatePolicyRequest,
  MemoryDiskCreatePolicySnapshot,
  MountDiskRequest,
  MountDiskResponse,
  CreateFileDiskRequest,
  CreateFileDiskResponse,
  CreateNewFileDiskRequest,
  CreateNewFileDiskResponse,
  CreateMemoryDiskRequest,
  CreateMemoryDiskResponse,
  DeleteDiskRequest,
  DeleteDiskResponse,
  UndoDeleteDiskRequest,
  CommitDeletedDiskRequest,
  EjectDiskRequest,
  StopDiskSyncRequest,
  FileFormatsResponse,
  HomeDiskListSnapshot,
  PickRawFilePathResponse,
  RetryInvalidNetworkDisksResponse,
  UpdateDiskRequest,
} from "../../entities/disk/model";

export async function resolveMemoryDiskCreatePolicy(
  request: MemoryDiskCreatePolicyRequest,
): Promise<MemoryDiskCreatePolicySnapshot> {
  return invoke<MemoryDiskCreatePolicySnapshot>("resolve_memory_disk_create_policy", {
    request,
  });
}

export async function queryHomeDiskList(): Promise<HomeDiskListSnapshot> {
  return invoke<HomeDiskListSnapshot>("query_home_disk_list");
}

export async function queryFileFormats(): Promise<FileFormatsResponse> {
  return invoke<FileFormatsResponse>("query_file_formats");
}

export async function retryInvalidNetworkDisks(): Promise<RetryInvalidNetworkDisksResponse> {
  return invoke<RetryInvalidNetworkDisksResponse>("retry_invalid_network_disks");
}

export async function createMemoryDisk(
  request: CreateMemoryDiskRequest,
): Promise<CreateMemoryDiskResponse> {
  return invoke<CreateMemoryDiskResponse>("create_memory_disk", { request });
}

export async function pickRawFilePath(): Promise<string | null> {
  const response = await invoke<PickRawFilePathResponse>("pick_raw_file_path");
  return response.filePath;
}

export async function pickNewRawFilePath(): Promise<string | null> {
  const response = await invoke<PickRawFilePathResponse>("pick_new_raw_file_path");
  return response.filePath;
}

export async function createFileDisk(
  request: CreateFileDiskRequest,
): Promise<CreateFileDiskResponse> {
  return invoke<CreateFileDiskResponse>("create_file_disk", { request });
}

export async function createNewFileDisk(
  request: CreateNewFileDiskRequest,
): Promise<CreateNewFileDiskResponse> {
  return invoke<CreateNewFileDiskResponse>("create_new_file_disk", { request });
}

export async function mountDisk(
  request: MountDiskRequest,
): Promise<MountDiskResponse> {
  return invoke<MountDiskResponse>("mount_disk", { request });
}

export async function ejectDisk(
  request: EjectDiskRequest,
): Promise<void> {
  return invoke<void>("eject_disk", { request });
}

export async function stopDiskSync(
  request: StopDiskSyncRequest,
): Promise<void> {
  return invoke<void>("stop_disk_sync", { request });
}

export async function deleteDisk(
  request: DeleteDiskRequest,
): Promise<DeleteDiskResponse> {
  return invoke<DeleteDiskResponse>("delete_disk", { request });
}

export async function undoDeleteDisk(
  request: UndoDeleteDiskRequest,
): Promise<void> {
  return invoke<void>("undo_delete_disk", { request });
}

export async function commitDeletedDisk(
  request: CommitDeletedDiskRequest,
): Promise<void> {
  return invoke<void>("commit_deleted_disk", { request });
}

export async function updateDisk(
  request: UpdateDiskRequest,
): Promise<void> {
  return invoke<void>("update_disk", { request });
}
