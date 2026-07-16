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
  persistNetworkServerTlsDecisions,
  restoreClientState,
} from "../../shared/api/appSessionClient";
import type { HomeDiskDisplayPhase } from "./homeDisplayMapper";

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
  undecidedTlsVisible: boolean;
  undecidedTlsServerAddrs: string[];
  undecidedTlsSelections: Record<string, boolean>;
  undecidedTlsSubmitting: boolean;
  undecidedTlsErrorText: string | null;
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
  const initialAutoMountCompleted = ref(false);
  const actionLoadingDiskId = ref<string | null>(null);
  const undecidedTlsVisible = ref(false);
  const undecidedTlsServerAddrs = ref<string[]>([]);
  const undecidedTlsSelections = ref<Record<string, boolean>>({});
  const undecidedTlsSubmitting = ref(false);
  const undecidedTlsErrorText = ref<string | null>(null);
  let stopNetworkRuntimeListener: (() => void) | null = null;
  let stopAppSessionRuntimeListener: (() => void) | null = null;
  let stopRuntimeRescanListener: (() => void) | null = null;
  let mainWindowReadyNotified = false;
  let appSessionReadyNotified = false;
  let rescanWaiters: Array<{
    resolve: () => void;
    reject: (error: Error) => void;
  }> = [];
  let homeDiskListRequestSeq = 0;
  let latestAppliedHomeDiskListSeq = 0;
  let backgroundRefreshInFlight = false;
  let backgroundRefreshQueued = false;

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
        await loadHomeDiskList({
          showLoading: false,
          preserveSnapshotOnError: true,
        });
      } while (backgroundRefreshQueued);
    } finally {
      backgroundRefreshInFlight = false;
    }
  }

  async function handleRescanRuntimeDisks(
    options: { awaitCompletion?: boolean } = {},
  ): Promise<HomeDiskListSnapshot | null> {
    errorText.value = null;

    try {
      await rescanRuntimeDisks();
      const rescanState = await queryRuntimeRescanState();
      rescanLoading.value = rescanState.running;

      if (options.awaitCompletion !== false && rescanState.running) {
        await waitForActiveRescan();
        const settledState = await queryRuntimeRescanState();
        rescanLoading.value = settledState.running;
      }

      return loadHomeDiskList({
        showLoading: false,
        preserveSnapshotOnError: true,
      });
    } catch (error) {
      errorText.value = getErrorMessage(error);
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
    if (initialAutoMountCompleted.value) {
      return;
    }

    initialAutoMountCompleted.value = true;

    const localDiskIds = snapshot.disks
      .filter((disk) => disk.autoMount && disk.status === "unmounted")
      .map((disk) => disk.localDiskId);

    for (const localDiskId of localDiskIds) {
      await handleMountDisk(localDiskId, { silentSuccess: true });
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

  function settleRescanWaiters(errorTextValue: string | null = null) {
    const waiters = rescanWaiters;
    rescanWaiters = [];

    if (errorTextValue === null) {
      waiters.forEach((waiter) => waiter.resolve());
      return;
    }

    waiters.forEach((waiter) => waiter.reject(new Error(errorTextValue)));
  }

  function handleRuntimeRescanLifecycleEvent(payload: RuntimeRescanLifecycleEvent) {
    if (payload.phase === "started") {
      rescanLoading.value = true;
      return;
    }

    rescanLoading.value = false;

    if (payload.phase === "failed") {
      errorText.value = resolveRescanFailureText(payload.errorText);
      settleRescanWaiters(errorText.value);
      return;
    }

    settleRescanWaiters();
  }

  function handleAppSessionRuntimeEvent(payload: AppSessionRuntimeEvent) {
    appSessionSnapshot.value = null;
    appSessionPhase.value = payload.phase;
    appSessionStatusText.value = payload.statusText;
    diskDisplayPhase.value = "startup";
  }

  function waitForActiveRescan(): Promise<void> {
    if (!rescanLoading.value) {
      return Promise.resolve();
    }

    return new Promise<void>((resolve, reject) => {
      rescanWaiters.push({ resolve, reject });
    });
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

  function openUndecidedTlsDecision(serverAddrs: string[]): void {
    const normalizedServerAddrs = Array.from(
      new Set(serverAddrs.map((value) => value.trim()).filter((value) => value.length > 0)),
    ).sort((left, right) => left.localeCompare(right));

    undecidedTlsServerAddrs.value = normalizedServerAddrs;
    undecidedTlsSelections.value = Object.fromEntries(
      normalizedServerAddrs.map((serverAddr) => [serverAddr, true]),
    );
    undecidedTlsSubmitting.value = false;
    undecidedTlsErrorText.value = null;
    undecidedTlsVisible.value = normalizedServerAddrs.length > 0;
    appSessionStatusText.value = "等待强制 TLS 决策";
  }

  function clearUndecidedTlsDecision(): void {
    undecidedTlsVisible.value = false;
    undecidedTlsServerAddrs.value = [];
    undecidedTlsSelections.value = {};
    undecidedTlsSubmitting.value = false;
    undecidedTlsErrorText.value = null;
  }

  function updateUndecidedTlsSelection(serverAddr: string, requireTls: boolean): void {
    if (!undecidedTlsServerAddrs.value.includes(serverAddr)) {
      return;
    }

    undecidedTlsSelections.value = {
      ...undecidedTlsSelections.value,
      [serverAddr]: requireTls,
    };
  }

  async function continueOpenAppSessionFlow(): Promise<void> {
    await runOpenAppSessionFlow();
    await ensureAppSessionReady();
  }

  async function confirmUndecidedTlsDecisions(): Promise<void> {
    if (!undecidedTlsVisible.value || undecidedTlsSubmitting.value) {
      return;
    }

    undecidedTlsSubmitting.value = true;
    undecidedTlsErrorText.value = null;

    try {
      await persistNetworkServerTlsDecisions(undecidedTlsSelections.value);
      clearUndecidedTlsDecision();
      await continueOpenAppSessionFlow();
    } catch (error) {
      undecidedTlsErrorText.value = getErrorMessage(error);
    } finally {
      undecidedTlsSubmitting.value = false;
    }
  }

  async function bootstrapHomePage() {
    loading.value = true;
    errorText.value = null;
    actionLoadingDiskId.value = null;
    appSessionSnapshot.value = null;
    appSessionPhase.value = "initializing";
    appSessionStatusText.value = "正在恢复配置";
    diskDisplayPhase.value = "startup";
    initialAutoMountCompleted.value = false;
    appSessionReadyNotified = false;
    clearUndecidedTlsDecision();

    try {
      const restoreSnapshot = await restoreClientState();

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

      if (restoreSnapshot.undecidedNetworkServerAddrs.length > 0) {
        openUndecidedTlsDecision(restoreSnapshot.undecidedNetworkServerAddrs);
        return;
      }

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
    initialAutoMountCompleted.value = false;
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
      const snapshot = await queryRuntimeRescanState();
      rescanLoading.value = snapshot.running;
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
    settleRescanWaiters("页面已关闭");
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
    undecidedTlsVisible,
    undecidedTlsServerAddrs,
    undecidedTlsSelections,
    undecidedTlsSubmitting,
    undecidedTlsErrorText,
    updateUndecidedTlsSelection,
    confirmUndecidedTlsDecisions,
    appSessionPhase,
    appSessionSnapshot,
    appSessionStatusText,
  };
}
