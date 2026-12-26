import { ElMessage } from "element-plus";
import { computed, reactive, ref, watch, type Ref } from "vue";
import type { NetworkDraftItem } from "../../entities/disk/model";
import {
  addNetworkDraftItem,
  createNetworkDraft,
  disposeNetworkDraft,
  removeNetworkDraftItem,
  submitNetworkDraft,
} from "../../shared/api/networkDiskClient";
import { mapNetworkDraftError } from "./networkDraftError";

interface UseNetworkDraftFlowOptions {
  visible: Ref<boolean>;
  interactionLocked: Ref<boolean>;
  closeDialog: () => void;
  onCreated: () => void;
}

export function useNetworkDraftFlow(options: UseNetworkDraftFlowOptions) {
  const form = reactive({
    serverUrl: "",
    diskName: "",
    claimCode: "",
  });

  const testing = ref(false);
  const adding = ref(false);
  const submitting = ref(false);
  const disposingDraft = ref(false);
  const removingRemoteDiskId = ref<string | null>(null);
  const errorText = ref<string | null>(null);
  const itemErrors = ref<Record<string, string>>({});
  const draftId = ref<string | null>(null);
  const draftServerUrl = ref("");
  const draftItems = ref<NetworkDraftItem[]>([]);

  const normalizedServerUrl = computed(() => form.serverUrl.trim());
  const busy = computed(
    () =>
      options.interactionLocked.value ||
      testing.value ||
      adding.value ||
      submitting.value ||
      disposingDraft.value ||
      removingRemoteDiskId.value !== null,
  );
  const canEditDraft = computed(() => draftId.value !== null && !busy.value);
  const canAddItem = computed(
    () =>
      canEditDraft.value &&
      form.diskName.trim().length > 0 &&
      form.claimCode.trim().length > 0,
  );
  const canSubmit = computed(() => canEditDraft.value && draftItems.value.length > 0);
  const connectionStatusText = computed(() => {
    if (testing.value) {
      return "测试连接中";
    }

    if (draftId.value) {
      return `已连接 · ${draftServerUrl.value}`;
    }

    return "尚未测试";
  });
  const connectionStatusClass = computed(() => {
    if (testing.value) {
      return "network-dialog__status-badge--testing";
    }

    if (draftId.value) {
      return "network-dialog__status-badge--ready";
    }

    return "network-dialog__status-badge--idle";
  });

  let revision = 0;
  function current(version: number, id?: string): boolean {
    return version === revision && options.visible.value && (id === undefined || id === draftId.value);
  }

  watch(options.visible, (visible) => {
    revision++;
    testing.value = adding.value = submitting.value = false;
    removingRemoteDiskId.value = null;
    if (visible) {
      if (!draftId.value) {
        resetAllState();
      }
      return;
    }

    void closeDraftSession();
  });

  watch(normalizedServerUrl, (nextServerUrl) => {
    if (!draftId.value || disposingDraft.value) {
      return;
    }

    if (nextServerUrl === draftServerUrl.value) {
      return;
    }

    void resetDraftForServerChange();
  });

  function resetAllState() {
    form.serverUrl = "";
    form.diskName = "";
    form.claimCode = "";
    errorText.value = null;
    itemErrors.value = {};
    testing.value = false;
    adding.value = false;
    submitting.value = false;
    disposingDraft.value = false;
    removingRemoteDiskId.value = null;
    clearDraftState();
  }

  function resetDraftInputs() {
    form.diskName = "";
    form.claimCode = "";
    errorText.value = null;
    itemErrors.value = {};
    adding.value = false;
    removingRemoteDiskId.value = null;
    draftItems.value = [];
  }

  function clearDraftState() {
    draftId.value = null;
    draftServerUrl.value = "";
    draftItems.value = [];
    itemErrors.value = {};
  }

  function validateServerUrl(): string | null {
    if (normalizedServerUrl.value.length === 0) {
      return "服务器地址不能为空";
    }

    return null;
  }

  function validateDraftItem(): string | null {
    if (form.diskName.trim().length === 0) {
      return "磁盘名称不能为空";
    }

    if (form.claimCode.trim().length === 0) {
      return "领盘码不能为空";
    }

    return null;
  }

  async function closeDraftSession() {
    if (!draftId.value) {
      resetAllState();
      return;
    }

    const disposed = await disposeCurrentDraft();
    if (disposed) {
      resetAllState();
    }
  }

  async function resetDraftForServerChange() {
    if (!draftId.value) {
      return;
    }

    const previousServerUrl = draftServerUrl.value;
    const disposed = await disposeCurrentDraft();
    if (!disposed) {
      form.serverUrl = previousServerUrl;
      return;
    }

    resetDraftInputs();
  }

  async function disposeCurrentDraft(): Promise<boolean> {
    if (!draftId.value || disposingDraft.value) {
      return draftId.value === null;
    }

    const currentDraftId = draftId.value;
    disposingDraft.value = true;
    let disposed = false;

    try {
      await disposeNetworkDraft({ draftId: currentDraftId });
      disposed = true;
    } catch {
      errorText.value = "网络盘草稿清理失败";
      ElMessage.error("网络盘草稿清理失败");
    } finally {
      disposingDraft.value = false;
      if (disposed && draftId.value === currentDraftId) {
        clearDraftState();
      }
    }

    return disposed;
  }

  async function handleTestConnection() {
    if (busy.value) {
      return;
    }

    const error = validateServerUrl();
    if (error) {
      errorText.value = error;
      ElMessage.error(error);
      return;
    }

    const serverUrl = normalizedServerUrl.value;
    if (draftId.value && draftServerUrl.value === serverUrl) {
      errorText.value = null;
      ElMessage.success("测试连接成功");
      return;
    }

    const version = revision;
    testing.value = true;
    try {
      if (draftId.value) {
        const disposed = await disposeCurrentDraft();
        if (!disposed || !current(version) || serverUrl !== normalizedServerUrl.value) {
          return;
        }
      }

      const snapshot = await createNetworkDraft({
        serverUrl,
      });
      if (!current(version) || serverUrl !== normalizedServerUrl.value) {
        await disposeNetworkDraft({ draftId: snapshot.draftId }).catch(() => {});
        return;
      }

      draftId.value = snapshot.draftId;
      draftServerUrl.value = snapshot.serverUrl;
      draftItems.value = snapshot.items;
      itemErrors.value = {};
      errorText.value = null;
      ElMessage.success("测试连接成功");
    } catch (error) {
      if (!current(version)) return;
      const message = mapNetworkDraftError(error, "测试连接失败");
      errorText.value = message;
      ElMessage.error(message);
    } finally {
      if (version === revision) testing.value = false;
    }
  }

  async function handleAddDraftItem() {
    if (busy.value) {
      return;
    }

    const error = validateDraftItem();
    if (error) {
      errorText.value = error;
      ElMessage.error(error);
      return;
    }

    if (!draftId.value) {
      errorText.value = "请先测试连接";
      ElMessage.error("请先测试连接");
      return;
    }

    const id = draftId.value;
    const version = revision;
    adding.value = true;
    try {
      const snapshot = await addNetworkDraftItem({
        draftId: id,
        diskName: form.diskName.trim(),
        claimCode: form.claimCode.trim(),
      });
      if (!current(version, id)) {
        return;
      }

      draftItems.value = snapshot.items;
      itemErrors.value = {};
      form.diskName = "";
      form.claimCode = "";
      errorText.value = null;
    } catch (error) {
      if (!current(version, id)) return;
      const message = mapNetworkDraftError(error, "添加网络盘失败");
      errorText.value = message;
      ElMessage.error(message);
    } finally {
      if (version === revision) adding.value = false;
    }
  }

  async function handleRemoveDraftItem(remoteDiskId: string) {
    if (busy.value) {
      return;
    }

    if (!draftId.value) {
      return;
    }

    const id = draftId.value;
    const version = revision;
    removingRemoteDiskId.value = remoteDiskId;
    try {
      const snapshot = await removeNetworkDraftItem({
        draftId: id,
        remoteDiskId,
      });
      if (!current(version, id)) {
        return;
      }

      draftItems.value = snapshot.items;
      errorText.value = null;
    } catch {
      if (!current(version, id)) return;
      ElMessage.error("移除网络盘失败");
    } finally {
      if (version === revision) removingRemoteDiskId.value = null;
    }
  }

  async function handleSubmit() {
    if (busy.value) {
      return;
    }

    if (!draftId.value) {
      errorText.value = "请先测试连接";
      ElMessage.error("请先测试连接");
      return;
    }

    if (draftItems.value.length === 0) {
      errorText.value = "当前没有可提交的网络盘";
      ElMessage.error("当前没有可提交的网络盘");
      return;
    }

    const id = draftId.value;
    const version = revision;
    submitting.value = true;
    try {
      const result = await submitNetworkDraft({ draftId: id });
      if (!current(version, id)) {
        if (result.committed) options.onCreated();
        return;
      }
      if (!result.committed) {
        itemErrors.value = Object.fromEntries(
          result.itemErrors.map((item) => [
            item.remoteDiskId,
            mapNetworkDraftError(item.error, item.error.message || "提交失败"),
          ]),
        );
        if (result.connectionError) {
          errorText.value = result.connectionError.message;
          ElMessage.error(result.connectionError.message);
        } else if (result.itemErrors.length > 0) {
          errorText.value = null;
          ElMessage.error("部分网络盘无法提交");
        }
        return;
      }
      clearDraftState();
      options.onCreated();
      ElMessage.success("网络盘已提交");
      options.closeDialog();
    } catch (error) {
      if (!current(version, id)) return;
      const message = mapNetworkDraftError(error, "提交网络盘失败");
      errorText.value = message;
      ElMessage.error(message);
    } finally {
      if (version === revision) submitting.value = false;
    }
  }

  function handleCancel() {
    options.closeDialog();
  }

  return {
    adding,
    canAddItem,
    canEditDraft,
    canSubmit,
    connectionStatusClass,
    connectionStatusText,
    draftItems,
    itemErrors,
    errorText,
    form,
    handleAddDraftItem,
    handleCancel,
    handleRemoveDraftItem,
    handleSubmit,
    handleTestConnection,
    removingRemoteDiskId,
    submitting,
    testing,
  };
}
