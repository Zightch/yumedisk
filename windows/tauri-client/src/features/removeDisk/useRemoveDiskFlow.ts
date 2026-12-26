import { h, onBeforeUnmount } from "vue";
import type { NotificationHandle } from "element-plus";
import { ElMessage, ElMessageBox, ElNotification } from "element-plus";
import type { HomeDiskListItem } from "../../entities/disk/model";
import {
  commitDeletedDisk,
  deleteDisk,
  undoDeleteDisk,
} from "../../shared/api/diskClient";
import { getErrorCode, getErrorMessage } from "../../shared/errors/apiError";
import DeleteDiskNotification from "./DeleteDiskNotification.vue";

const DELETE_NOTIFICATION_DURATION_MS = 3400;
const DELETE_NOTIFICATION_LEAVE_MS = 450;

interface PendingDeleteNotice {
  deletionId: string;
  closed: boolean;
  handle: NotificationHandle;
  commitTimerId: number | null;
  undoing: boolean;
  undone: boolean;
}

export function useRemoveDiskFlow(options: {
  actionLoadingDiskIds: { value: Record<string, true> };
  startAction: (localDiskId: string) => void;
  finishAction: (localDiskId: string) => void;
  loadHomeDiskList: (options?: { showLoading?: boolean }) => Promise<unknown>;
}) {
  const pendingNotices = new Map<string, PendingDeleteNotice>();

  let unmounted = false;

  function clearCommitTimer(notice: PendingDeleteNotice): void {
    if (notice.commitTimerId !== null) {
      window.clearTimeout(notice.commitTimerId);
      notice.commitTimerId = null;
    }
  }

  function forgetNotice(deletionId: string): void {
    const notice = pendingNotices.get(deletionId);
    if (!notice) {
      return;
    }

    clearCommitTimer(notice);
    pendingNotices.delete(deletionId);
  }

  function scheduleDeleteCommit(notice: PendingDeleteNotice): void {
    if (!notice.closed || notice.undoing || notice.undone || notice.commitTimerId !== null) {
      return;
    }

    // Element Plus fires onClose before the leave transition completes.
    notice.commitTimerId = window.setTimeout(async () => {
      notice.commitTimerId = null;
      pendingNotices.delete(notice.deletionId);

      try {
        await commitDeletedDisk({ deletionId: notice.deletionId });
      } catch (error) {
        if (getErrorCode(error) !== "pending-deletion-not-found") {
          ElMessage.error(getErrorMessage(error));
        }
      }
    }, DELETE_NOTIFICATION_LEAVE_MS);
  }

  async function handleUndoDelete(deletionId: string): Promise<void> {
    const notice = pendingNotices.get(deletionId);
    if (!notice || notice.undoing || notice.undone) {
      return;
    }

    notice.undoing = true;
    clearCommitTimer(notice);

    try {
      await undoDeleteDisk({ deletionId });
      notice.undone = true;
      forgetNotice(deletionId);
      notice.handle.close();
      await options.loadHomeDiskList({ showLoading: false });
      ElMessage.success("已撤销删除");
    } catch (error) {
      notice.undoing = false;
      scheduleDeleteCommit(notice);
      ElMessage.error(getErrorMessage(error));
    }
  }

  function showDeleteNotification(disk: HomeDiskListItem, deletionId: string): void {
    const notice = {} as PendingDeleteNotice;

    const handle = ElNotification({
      title: "删除成功",
      position: "bottom-left",
      duration: DELETE_NOTIFICATION_DURATION_MS,
      customClass: "remove-disk-notification-shell",
      message: h(DeleteDiskNotification, {
        diskName: disk.diskName,
        onUndo: () => {
          void handleUndoDelete(deletionId);
        },
      }),
      onClose: () => {
        notice.closed = true;
        scheduleDeleteCommit(notice);
      },
    });

    notice.deletionId = deletionId;
    notice.closed = false;
    notice.handle = handle;
    notice.commitTimerId = null;
    notice.undoing = false;
    notice.undone = false;
    pendingNotices.set(deletionId, notice);
  }

  async function removeDisk(disk: HomeDiskListItem): Promise<void> {
    if (options.actionLoadingDiskIds.value[disk.localDiskId]) {
      return;
    }

    try {
      await ElMessageBox.confirm(
        `确认删除 ${disk.diskName}？删除后可以在左下角通知中撤销。`,
        "确认删除",
        {
          type: "warning",
          confirmButtonText: "删除",
          cancelButtonText: "取消",
          autofocus: false,
          closeOnClickModal: false,
          closeOnPressEscape: true,
        },
      );
    } catch (error) {
      if (error === "cancel" || error === "close") {
        return;
      }
      throw error;
    }

    if (unmounted || options.actionLoadingDiskIds.value[disk.localDiskId]) return;
    options.startAction(disk.localDiskId);

    try {
      const response = await deleteDisk({ localDiskId: disk.localDiskId });
      if (unmounted) {
        await commitDeletedDisk({ deletionId: response.deletionId });
        return;
      }
      showDeleteNotification(disk, response.deletionId);
      await options.loadHomeDiskList({ showLoading: false });
    } catch (error) {
      ElMessage.error(getErrorMessage(error));
    } finally {
      options.finishAction(disk.localDiskId);
    }
  }

  onBeforeUnmount(() => {
    unmounted = true;
    for (const notice of pendingNotices.values()) {
      notice.closed = true;
      notice.handle.close();
      scheduleDeleteCommit(notice);
    }
    pendingNotices.clear();
  });

  return {
    removeDisk,
  };
}
