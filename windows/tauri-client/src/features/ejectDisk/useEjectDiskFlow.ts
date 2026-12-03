import { ElMessage, ElMessageBox } from "element-plus";
import type { Action, ElMessageBoxOptions, MessageBoxState } from "element-plus";
import { ref } from "vue";
import type { HomeDiskListItem } from "../../entities/disk/model";
import { ejectDisk } from "../../shared/api/diskClient";
import {
  getErrorCode,
  getErrorMessage,
} from "../../shared/api/appSessionClient";

const CACHE_BUSY_ERROR_CODE = "disk-cache-busy";
const CACHE_CONFIRM_DELAY_MS = 3000;

export function useEjectDiskFlow(options: {
  actionLoadingDiskIds: { value: Record<string, true> };
  startAction: (localDiskId: string) => void;
  finishAction: (localDiskId: string) => void;
  interactionDisabled: { value: boolean };
  runtimeDisks: { value: HomeDiskListItem[] };
  loadHomeDiskList: (options?: { showLoading?: boolean }) => Promise<unknown>;
}) {
  async function confirmCachedEject(disk: HomeDiskListItem): Promise<void> {
    const confirmButtonDisabled = ref(true);
    const confirmButtonText = ref("拔出 (3)");
    // MessageBox copies these refs into its internal state, keeping its native button semantics reactive.
    const messageBoxOptions = {
      type: "warning",
      confirmButtonText: confirmButtonText as unknown as string,
      confirmButtonDisabled: confirmButtonDisabled as unknown as boolean,
      cancelButtonText: "取消",
      customClass: "eject-cache-message-box",
      autofocus: false,
      closeOnClickModal: false,
      closeOnPressEscape: true,
      beforeClose: (action: Action, instance: MessageBoxState, done: () => void) => {
        if (action === "confirm" && confirmButtonDisabled.value) {
          instance.confirmButtonDisabled = true;
          return;
        }

        done();
      },
    } satisfies ElMessageBoxOptions & { confirmButtonDisabled: boolean };

    const messageBoxPromise = ElMessageBox.confirm(
      "当前磁盘还处于缓存状态，直接拔出可能导致数据损坏",
      "警告",
      messageBoxOptions,
    );
    const countdownDeadline = Date.now() + CACHE_CONFIRM_DELAY_MS;
    const updateCountdown = () => {
      const remainingMs = countdownDeadline - Date.now();
      if (remainingMs <= 0) {
        confirmButtonDisabled.value = false;
        confirmButtonText.value = "拔出";
        return;
      }

      confirmButtonText.value = `拔出 (${Math.ceil(remainingMs / 1000)})`;
    };
    updateCountdown();
    const countdownTimerId = window.setInterval(() => {
      updateCountdown();
      if (!confirmButtonDisabled.value) {
        window.clearInterval(countdownTimerId);
      }
    }, 100);

    try {
      await messageBoxPromise;
    } catch (error) {
      if (error === "cancel" || error === "close") {
        return;
      }

      throw error;
    } finally {
      window.clearInterval(countdownTimerId);
    }

    await executeEject(disk.localDiskId, true);
  }

  async function executeEject(localDiskId: string, allowCacheBusy: boolean): Promise<void> {
    if (options.actionLoadingDiskIds.value[localDiskId]) {
      return;
    }

    options.startAction(localDiskId);

    try {
      await ejectDisk({ localDiskId, allowCacheBusy });
      ElMessage.success("磁盘已拔出");
      await options.loadHomeDiskList({ showLoading: false });
    } catch (error) {
      if (!allowCacheBusy && getErrorCode(error) === CACHE_BUSY_ERROR_CODE) {
        const disk = options.runtimeDisks.value.find(
          (item) => item.localDiskId === localDiskId,
        );
        if (disk) {
          options.finishAction(localDiskId);
          await confirmCachedEject(disk);
          return;
        }
      }

      ElMessage.error(getErrorMessage(error));
    } finally {
      options.finishAction(localDiskId);
    }
  }

  async function handleEjectDisk(localDiskId: string): Promise<void> {
    if (
      options.interactionDisabled.value ||
      options.actionLoadingDiskIds.value[localDiskId]
    ) {
      return;
    }

    const disk = options.runtimeDisks.value.find(
      (item) => item.localDiskId === localDiskId,
    );
    if (!disk) {
      ElMessage.error("磁盘不存在");
      return;
    }

    if (disk.unflushedWrites) {
      await confirmCachedEject(disk);
      return;
    }

    await executeEject(localDiskId, false);
  }

  return {
    handleEjectDisk,
  };
}
