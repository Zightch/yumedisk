import { formatBytes } from "../../shared/format/formatBytes";
import type { HomeDiskListItem } from "./model";

export function formatDiskKindText(disk: HomeDiskListItem): string {
  if (disk.media.kind === "memory") {
    return `内存盘 · ${disk.media.memoryKind === "denseMem" ? "稠密" : "稀疏"}`;
  }

  if (disk.media.kind === "network") {
    return `网络盘 · ${formatDiskCapacityText(disk)}`;
  }

  const format = disk.media.fileFormat?.trim();
  return format ? `文件盘 · ${format.toUpperCase()}` : "文件盘";
}

export function formatDiskCapacityText(disk: HomeDiskListItem): string {
  return formatBytes(disk.media.capacityBytes);
}

export function formatDiskSummaryText(disk: HomeDiskListItem): string {
  if (disk.media.kind === "network") {
    return formatDiskKindText(disk);
  }

  return `${formatDiskKindText(disk)} · ${formatDiskCapacityText(disk)}`;
}

export function formatDiskDetailText(disk: HomeDiskListItem): string | null {
  if (disk.media.kind === "file") {
    return disk.media.filePath;
  }

  if (disk.media.kind === "network") {
    return `${disk.media.serverUrl} · ${disk.media.remoteDiskId}`;
  }

  return null;
}
