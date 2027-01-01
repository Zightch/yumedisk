import { listen } from "@tauri-apps/api/event";
import { onMounted, onUnmounted, ref } from "vue";
import type {
  HomeDiskListItem,
  HomeDiskListSnapshot,
} from "../../entities/disk/model";
import { mountDisk, queryHomeDiskList } from "../../shared/api/diskClient";
import { getErrorMessage, getErrorImageState } from "../../shared/errors/apiError";

export interface LoadHomeDiskListOptions {
  showLoading?: boolean;
  preserveSnapshotOnError?: boolean;
}

export function useHomeDiskCatalog() {
  const runtimeDisks = ref<HomeDiskListItem[]>([]);
  const mountedCount = ref(0);
  const maxDiskCount = ref(0);
  const loading = ref(true);
  const errorText = ref<string | null>(null);
  const actionLoadingDiskIds = ref<Record<string, true>>({});
  let stopNetworkRuntimeListener: (() => void) | null = null;
  let runtimeListenerReady: Promise<void> | null = null;
  let homeDiskListRequestSeq = 0;
  let latestAppliedHomeDiskListSeq = 0;
  let disposed = false;
  let foregroundRequests = 0;
  let backgroundRefreshInFlight = false;
  let backgroundRefreshQueued = false;

  function applyHomeDiskListSnapshot(snapshot: HomeDiskListSnapshot): void {
    runtimeDisks.value = snapshot.disks;
    mountedCount.value = snapshot.mountedCount;
    maxDiskCount.value = snapshot.maxDiskCount;
  }

  async function runHomeDiskListOperation(
    operation: () => Promise<HomeDiskListSnapshot>,
    options: LoadHomeDiskListOptions = {},
  ): Promise<HomeDiskListSnapshot | null> {
    const requestSeq = ++homeDiskListRequestSeq;
    const showLoading = options.showLoading ?? true;
    const preserveSnapshotOnError = options.preserveSnapshotOnError ?? false;
    if (showLoading) {
      foregroundRequests++;
      loading.value = true;
    }

    errorText.value = null;

    try {
      const snapshot = await operation();
      if (requestSeq >= latestAppliedHomeDiskListSeq) {
        latestAppliedHomeDiskListSeq = requestSeq;
        applyHomeDiskListSnapshot(snapshot);
      }
      return snapshot;
    } catch (error) {
      const isLatestRequest = requestSeq >= latestAppliedHomeDiskListSeq;
      if (!preserveSnapshotOnError) {
        if (isLatestRequest) {
          runtimeDisks.value = [];
          mountedCount.value = 0;
          maxDiskCount.value = 0;
        }
      }
      if (isLatestRequest) {
        latestAppliedHomeDiskListSeq = requestSeq;
        errorText.value = getErrorMessage(error);
      }
      return null;
    } finally {
      if (showLoading && --foregroundRequests === 0) {
        loading.value = false;
      }
    }
  }

  async function loadHomeDiskList(
    options: LoadHomeDiskListOptions = {},
  ): Promise<HomeDiskListSnapshot | null> {
    return runHomeDiskListOperation(queryHomeDiskList, options);
  }

  async function refreshHomeDiskListInBackground(): Promise<void> {
    if (backgroundRefreshInFlight) {
      backgroundRefreshQueued = true;
      return;
    }

    backgroundRefreshInFlight = true;
    try {
      do {
        backgroundRefreshQueued = false;
        await loadHomeDiskList({
          showLoading: false,
          preserveSnapshotOnError: true,
        });
      } while (backgroundRefreshQueued);
    } finally {
      backgroundRefreshInFlight = false;
    }
  }

  function beginBootstrap(): void {
    loading.value = true;
    errorText.value = null;
    actionLoadingDiskIds.value = {};
  }

  function setLoading(value: boolean): void {
    loading.value = value;
  }

  function clearError(): void {
    errorText.value = null;
  }

  function resetActions(): void {
    actionLoadingDiskIds.value = {};
  }

  function startAction(localDiskId: string): void {
    actionLoadingDiskIds.value = { ...actionLoadingDiskIds.value, [localDiskId]: true };
  }

  function finishAction(localDiskId: string): void {
    if (!actionLoadingDiskIds.value[localDiskId]) {
      return;
    }

    const next: Record<string, true> = { ...actionLoadingDiskIds.value };
    delete next[localDiskId];
    actionLoadingDiskIds.value = next;
  }

  async function handleMountDisk(
    localDiskId: string,
    repair = false,
  ): Promise<{ ok: boolean; errorText: string | null; imageState: string | null }> {
    startAction(localDiskId);

    try {
      await mountDisk({ localDiskId, repair });
      await loadHomeDiskList({ showLoading: false });
      return { ok: true, errorText: null, imageState: null };
    } catch (error) {
      return {
        ok: false,
        errorText: getErrorMessage(error),
        imageState: getErrorImageState(error),
      };
    } finally {
      finishAction(localDiskId);
    }
  }

  function ensureNetworkRuntimeListener(): Promise<void> {
    if (runtimeListenerReady === null) {
      runtimeListenerReady = (async () => {
        const stop = await listen("network-runtime-changed", () => {
          void refreshHomeDiskListInBackground();
        });
        if (disposed) stop();
        else stopNetworkRuntimeListener = stop;
      })().catch((error) => {
        runtimeListenerReady = null;
        throw error;
      });
    }
    return runtimeListenerReady;
  }

  onMounted(() => {
    void ensureNetworkRuntimeListener().catch((error) => {
      errorText.value = getErrorMessage(error);
    });
  });

  onUnmounted(() => {
    disposed = true;
    stopNetworkRuntimeListener?.();
    stopNetworkRuntimeListener = null;
    runtimeListenerReady = null;
  });

  return {
    actionLoadingDiskIds,
    beginBootstrap,
    clearError,
    ensureNetworkRuntimeListener,
    errorText,
    finishAction,
    handleMountDisk,
    loadHomeDiskList,
    loading,
    maxDiskCount,
    mountedCount,
    resetActions,
    runtimeDisks,
    setLoading,
    startAction,
  };
}
