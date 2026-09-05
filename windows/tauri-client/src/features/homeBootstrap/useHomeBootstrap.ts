import { listen } from "@tauri-apps/api/event";
import { nextTick, onMounted, onUnmounted, ref } from "vue";
import type {
  HomeDiskListItem,
  HomeDiskListSnapshot,
  RuntimeRescanLifecycleEvent,
} from "../../entities/disk/model";
import type {
  AppSessionPhase,
  AppSessionRuntimeEvent,
  AppSessionSnapshot,
} from "../../entities/appSession/model";
import {
  mountDisk,
  queryRuntimeRescanState,
  queryHomeDiskList,
  rescanRuntimeDisks,
} from "../../shared/api/diskClient";
import {
  getErrorDetail,
  getErrorMessage,
  notifyAppSessionReady,
  notifyMainWindowReady,
  openAppSession,
  restoreClientState,
} from "../../shared/api/appSessionClient";
import type { HomeDiskDisplayPhase } from "./homeDisplayMapper";

const RUNTIME_RESCAN_POLL_INTERVAL_MS = 100;
const RUNTIME_RESCAN_WAIT_TIMEOUT_MS = 30_000;

export interface HomeBootstrapState {
  runtimeDisks: HomeDiskListItem[];
  autoMountCount: number;
  loading: boolean;
  rescanLoading: boolean;
  errorText: string | null;
  appSessionPhase: AppSessionPhase;
  appSessionStatusText: string | null;
  diskDisplayPhase: HomeDiskDisplayPhase;
  appSessionSnapshot: AppSessionSnapshot | null;
}

export function useHomeBootstrap() {
  const runtimeDisks = ref<HomeDiskListItem[]>([]);
  const autoMountCount = ref(0);
  const loading = ref(true);
  const rescanLoading = ref(false);
  const errorText = ref<string | null>(null);
  const appSessionPhase = ref<AppSessionPhase>("initializing");
  const appSessionStatusText = ref<string | null>("正在恢复配置");
  const diskDisplayPhase = ref<HomeDiskDisplayPhase>("startup");
  const appSessionSnapshot = ref<AppSessionSnapshot | null>(null);
  const pendingInitialAutoMountDiskIds = new Set<string>();
  const actionLoadingDiskId = ref<string | null>(null);
  let stopNetworkRuntimeListener: (() => void) | null = null;
  let stopAppSessionRuntimeListener: (() => void) | null = null;
  let stopRuntimeRescanListener: (() => void) | null = null;
  let mainWindowReadyNotified = false;
  let appSessionReadyNotified = false;
  let lastCompletedRescanRunId = 0;
  let homeDiskListRequestSeq = 0;
  let latestAppliedHomeDiskListSeq = 0;
  let backgroundRefreshInFlight = false;
  let backgroundRefreshQueued = false;
  let initialAutoMountInitialized = false;
  let initialAutoMountDrainInFlight = false;
  let initialAutoMountDrainQueued = false;
  const completedRuntimeRescans = new Map<number, boolean>();

  function applyHomeDiskListSnapshot(snapshot: HomeDiskListSnapshot): void {
    runtimeDisks.value = snapshot.disks;
    autoMountCount.value = snapshot.autoMountCount;
  }

  async function runHomeDiskListOperation(
    operation: () => Promise<HomeDiskListSnapshot>,
    options: { showLoading?: boolean; preserveSnapshotOnError?: boolean } = {},
  ): Promise<HomeDiskListSnapshot | null> {
    const requestSeq = ++homeDiskListRequestSeq;
    const showLoading = options.showLoading ?? true;
    const preserveSnapshotOnError = options.preserveSnapshotOnError ?? false;
    if (showLoading) {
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
          autoMountCount.value = 0;
        }
      }
      if (isLatestRequest) {
        latestAppliedHomeDiskListSeq = requestSeq;
        errorText.value = getErrorMessage(error);
      }
      return null;
    } finally {
      if (showLoading) {
        loading.value = false;
      }
    }
  }

  async function loadHomeDiskList(
    options: { showLoading?: boolean; preserveSnapshotOnError?: boolean } = {},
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
        const snapshot = await loadHomeDiskList({
          showLoading: false,
          preserveSnapshotOnError: true,
        });
        if (snapshot !== null) {
          await continueInitialAutoMount(snapshot);
        }
      } while (backgroundRefreshQueued);
    } finally {
      backgroundRefreshInFlight = false;
    }
  }

  async function syncRuntimeRescanState(): Promise<void> {
    const snapshot = await queryRuntimeRescanState();
    lastCompletedRescanRunId = Math.max(
      lastCompletedRescanRunId,
      snapshot.lastCompletedRunId,
    );
    rescanLoading.value = snapshot.running;
  }

  async function waitForRuntimeRescanCompletion(runId: number): Promise<boolean> {
    const deadline = Date.now() + RUNTIME_RESCAN_WAIT_TIMEOUT_MS;

    while (true) {
      const completed = completedRuntimeRescans.get(runId);
      if (completed !== undefined) {
        completedRuntimeRescans.delete(runId);
        return completed;
      }

      const snapshot = await queryRuntimeRescanState();
      lastCompletedRescanRunId = Math.max(
        lastCompletedRescanRunId,
        snapshot.lastCompletedRunId,
      );
      rescanLoading.value = snapshot.running;
      if (!snapshot.running && snapshot.lastCompletedRunId >= runId) {
        return true;
      }

      if (Date.now() >= deadline) {
        throw new Error("runtime-rescan-timeout");
      }

      await new Promise((resolve) => {
        window.setTimeout(resolve, RUNTIME_RESCAN_POLL_INTERVAL_MS);
      });
    }
  }

  async function handleRescanRuntimeDisks(): Promise<HomeDiskListSnapshot | null> {
    errorText.value = null;

    try {
      const start = await rescanRuntimeDisks();
      rescanLoading.value = start.running;
      const succeeded = await waitForRuntimeRescanCompletion(start.runId);
      if (!succeeded) {
        return null;
      }
      await syncRuntimeRescanState();

      return loadHomeDiskList({
        showLoading: false,
        preserveSnapshotOnError: true,
      });
    } catch (error) {
      errorText.value = getErrorMessage(error);
      try {
        await syncRuntimeRescanState();
      } catch {
        rescanLoading.value = false;
      }
      return null;
    }
  }

  async function handleMountDisk(
    localDiskId: string,
    options: { silentSuccess?: boolean } = {},
  ): Promise<{ ok: boolean; errorText: string | null }> {
    actionLoadingDiskId.value = localDiskId;

    try {
      await mountDisk({ localDiskId });
      await loadHomeDiskList({ showLoading: false });
      return { ok: true, errorText: null };
    } catch (error) {
      return {
        ok: false,
        errorText: options.silentSuccess
          ? `自动挂载失败：${getErrorMessage(error)}`
          : getErrorMessage(error),
      };
    } finally {
      actionLoadingDiskId.value = null;
    }
  }

  async function runInitialAutoMount(snapshot: HomeDiskListSnapshot) {
    if (!initialAutoMountInitialized) {
      for (const disk of snapshot.disks) {
        if (disk.autoMount) {
          pendingInitialAutoMountDiskIds.add(disk.localDiskId);
        }
      }
      initialAutoMountInitialized = true;
    }
    await continueInitialAutoMount(snapshot);
  }

  async function continueInitialAutoMount(snapshot: HomeDiskListSnapshot) {
    if (!initialAutoMountInitialized) {
      return;
    }
    if (initialAutoMountDrainInFlight) {
      initialAutoMountDrainQueued = true;
      return;
    }

    initialAutoMountDrainInFlight = true;
    let currentSnapshot = snapshot;
    try {
      do {
        initialAutoMountDrainQueued = false;
        const disksById = new Map(
          currentSnapshot.disks.map((disk) => [disk.localDiskId, disk]),
        );
        for (const localDiskId of [...pendingInitialAutoMountDiskIds]) {
          const disk = disksById.get(localDiskId);
          if (disk === undefined || !disk.autoMount || disk.status === "mounted") {
            pendingInitialAutoMountDiskIds.delete(localDiskId);
            continue;
          }
          if (disk.status !== "unmounted") {
            continue;
          }
          const result = await handleMountDisk(localDiskId, { silentSuccess: true });
          if (result.ok) {
            pendingInitialAutoMountDiskIds.delete(localDiskId);
          }
        }
        if (initialAutoMountDrainQueued) {
          const refreshed = await loadHomeDiskList({
            showLoading: false,
            preserveSnapshotOnError: true,
          });
          if (refreshed !== null) {
            currentSnapshot = refreshed;
          }
        }
      } while (initialAutoMountDrainQueued);
    } finally {
      initialAutoMountDrainInFlight = false;
    }
  }

  function setAppSessionFailureState(text: string): void {
    appSessionPhase.value = "failed";
    appSessionStatusText.value = text;
    diskDisplayPhase.value = "startup";
  }

  function resolveAppSessionFailureText(error: unknown): string {
    return getErrorDetail(error) ?? getErrorMessage(error);
  }

  function resolveRescanFailureText(errorTextValue: string | null): string {
    return errorTextValue ?? "重扫磁盘运行态失败";
  }

  function handleRuntimeRescanLifecycleEvent(payload: RuntimeRescanLifecycleEvent) {
    if (payload.phase === "started") {
      if (payload.runId <= lastCompletedRescanRunId) {
        return;
      }
      rescanLoading.value = true;
      return;
    }

    lastCompletedRescanRunId = Math.max(
      lastCompletedRescanRunId,
      payload.runId,
    );
    rescanLoading.value = false;

    const succeeded = payload.phase === "finished";
    for (const completedRunId of completedRuntimeRescans.keys()) {
      if (completedRunId <= payload.runId) {
        completedRuntimeRescans.delete(completedRunId);
      }
    }
    completedRuntimeRescans.set(payload.runId, succeeded);

    if (!succeeded) {
      errorText.value = resolveRescanFailureText(payload.errorText);
    }
  }

  function handleAppSessionRuntimeEvent(payload: AppSessionRuntimeEvent) {
    appSessionSnapshot.value = null;
    appSessionPhase.value = payload.phase;
    appSessionStatusText.value = payload.statusText;
    diskDisplayPhase.value = "startup";
  }

  async function ensureMainWindowReady(): Promise<void> {
    if (mainWindowReadyNotified) {
      return;
    }

    await nextTick();
    await notifyMainWindowReady();
    mainWindowReadyNotified = true;
  }

  async function runOpenAppSessionFlow(): Promise<boolean> {
    errorText.value = null;
    appSessionPhase.value = "initializing";
    diskDisplayPhase.value = "startup";
    appSessionStatusText.value = "正在打开 Backend 会话";

    try {
      appSessionSnapshot.value = await openAppSession();
      appSessionPhase.value = "ready";

      appSessionStatusText.value = "正在重扫磁盘运行态";
      const rescanSnapshot = await handleRescanRuntimeDisks();
      if (rescanSnapshot === null) {
        setAppSessionFailureState(resolveRescanFailureText(errorText.value));
        return false;
      }

      diskDisplayPhase.value = "normal";
      await nextTick();

      appSessionStatusText.value = "正在执行自动挂载";
      await runInitialAutoMount(rescanSnapshot);
      appSessionStatusText.value = appSessionSnapshot.value.stateText;
      return true;
    } catch (error) {
      appSessionSnapshot.value = null;
      setAppSessionFailureState(resolveAppSessionFailureText(error));
      errorText.value = getErrorMessage(error);
      return false;
    }
  }

  async function ensureAppSessionReady(): Promise<void> {
    if (appSessionReadyNotified) {
      return;
    }

    await notifyAppSessionReady();
    appSessionReadyNotified = true;
  }

  async function continueOpenAppSessionFlow(): Promise<void> {
    await runOpenAppSessionFlow();
    await ensureAppSessionReady();
  }

  async function bootstrapHomePage() {
    loading.value = true;
    errorText.value = null;
    actionLoadingDiskId.value = null;
    appSessionSnapshot.value = null;
    appSessionPhase.value = "initializing";
    appSessionStatusText.value = "正在恢复配置";
    diskDisplayPhase.value = "startup";
    pendingInitialAutoMountDiskIds.clear();
    initialAutoMountInitialized = false;
    initialAutoMountDrainInFlight = false;
    initialAutoMountDrainQueued = false;
    appSessionReadyNotified = false;

    try {
      await restoreClientState();

      appSessionStatusText.value = "正在加载磁盘配置";
      const snapshot = await loadHomeDiskList({ showLoading: false });
      if (snapshot === null) {
        setAppSessionFailureState(errorText.value ?? "加载磁盘配置失败");
        loading.value = false;
        await ensureMainWindowReady();
        await ensureAppSessionReady();
        return;
      }

      loading.value = false;
      await ensureMainWindowReady();

      await continueOpenAppSessionFlow();
    } catch (error) {
      appSessionSnapshot.value = null;
      setAppSessionFailureState(resolveAppSessionFailureText(error));
      errorText.value = getErrorMessage(error);
      await ensureMainWindowReady();
      await ensureAppSessionReady();
    } finally {
      loading.value = false;
    }
  }

  async function retryOpenAppSessionFlow(): Promise<boolean> {
    pendingInitialAutoMountDiskIds.clear();
    initialAutoMountInitialized = false;
    initialAutoMountDrainQueued = false;
    actionLoadingDiskId.value = null;
    return runOpenAppSessionFlow();
  }

  onMounted(() => {
    void (async () => {
      stopNetworkRuntimeListener = await listen("network-runtime-changed", () => {
        void refreshHomeDiskListInBackground();
      });
      stopAppSessionRuntimeListener = await listen<AppSessionRuntimeEvent>(
        "app-session-runtime-changed",
        (event) => {
          handleAppSessionRuntimeEvent(event.payload);
        },
      );
      stopRuntimeRescanListener = await listen<RuntimeRescanLifecycleEvent>(
        "runtime-rescan-state-changed",
        (event) => {
          handleRuntimeRescanLifecycleEvent(event.payload);
        },
      );
      await syncRuntimeRescanState();
      await bootstrapHomePage();
    })();
  });

  onUnmounted(() => {
    stopNetworkRuntimeListener?.();
    stopNetworkRuntimeListener = null;
    stopAppSessionRuntimeListener?.();
    stopAppSessionRuntimeListener = null;
    stopRuntimeRescanListener?.();
    stopRuntimeRescanListener = null;
  });

  return {
    actionLoadingDiskId,
    autoMountCount,
    diskDisplayPhase,
    errorText,
    handleMountDisk,
    handleRescanRuntimeDisks,
    loadHomeDiskList,
    loading,
    rescanLoading,
    retryOpenAppSessionFlow,
    runtimeDisks,
    appSessionPhase,
    appSessionSnapshot,
    appSessionStatusText,
  };
}
