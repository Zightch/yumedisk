import { listen } from "@tauri-apps/api/event";
import { nextTick, onMounted, onUnmounted, ref } from "vue";
import type {
  HomeDiskListItem,
  HomeDiskListSnapshot,
} from "../../entities/disk/model";
import type {
  AppSessionPhase,
  AppSessionRuntimeEvent,
  AppSessionSnapshot,
} from "../../entities/appSession/model";
import {
  mountDisk,
  queryHomeDiskList,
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
import { DEFAULT_THEME, applyTheme, type AppTheme } from "../../shared/theme/theme";
import { loadClientTheme } from "../../shared/api/themeClient";

export interface HomeBootstrapState {
  runtimeDisks: HomeDiskListItem[];
  mountedCount: number;
  maxDiskCount: number;
  loading: boolean;
  errorText: string | null;
  appSessionPhase: AppSessionPhase;
  appSessionStatusText: string | null;
  diskDisplayPhase: HomeDiskDisplayPhase;
  appSessionSnapshot: AppSessionSnapshot | null;
}

export function useHomeBootstrap() {
  const runtimeDisks = ref<HomeDiskListItem[]>([]);
  const mountedCount = ref(0);
  const maxDiskCount = ref(0);
  const loading = ref(true);
  const errorText = ref<string | null>(null);
  const appSessionPhase = ref<AppSessionPhase>("initializing");
  const appSessionStatusText = ref<string | null>("正在恢复配置");
  const diskDisplayPhase = ref<HomeDiskDisplayPhase>("startup");
  const appSessionSnapshot = ref<AppSessionSnapshot | null>(null);
  const clientTheme = ref<AppTheme>({ ...DEFAULT_THEME });
  const pendingInitialAutoMountDiskIds = new Set<string>();
  const actionLoadingDiskIds = ref<Record<string, true>>({});
  let stopNetworkRuntimeListener: (() => void) | null = null;
  let stopAppSessionRuntimeListener: (() => void) | null = null;
  let mainWindowReadyNotified = false;
  let appSessionReadyNotified = false;
  let homeDiskListRequestSeq = 0;
  let latestAppliedHomeDiskListSeq = 0;
  let backgroundRefreshInFlight = false;
  let backgroundRefreshQueued = false;
  let initialAutoMountInitialized = false;
  let initialAutoMountDrainInFlight = false;
  let initialAutoMountDrainQueued = false;

  function applyHomeDiskListSnapshot(snapshot: HomeDiskListSnapshot): void {
    runtimeDisks.value = snapshot.disks;
    mountedCount.value = snapshot.mountedCount;
    maxDiskCount.value = snapshot.maxDiskCount;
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

  function setAppSessionState(phase: AppSessionPhase, statusText: string | null): void {
    appSessionPhase.value = phase;
    appSessionStatusText.value = statusText;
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

  async function restoreClientTheme(): Promise<void> {
    try {
      const theme = await loadClientTheme();
      if (theme !== null) {
        clientTheme.value = theme;
        applyTheme(theme);
      }
    } catch {
      // Theme persistence is best effort; keep the default theme when it cannot be read.
    }
  }

  async function handleMountDisk(
    localDiskId: string,
    options: { silentSuccess?: boolean } = {},
  ): Promise<{ ok: boolean; errorText: string | null }> {
    startAction(localDiskId);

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
      finishAction(localDiskId);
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
    setAppSessionState("failed", text);
    diskDisplayPhase.value = "startup";
  }

  function resolveAppSessionFailureText(error: unknown): string {
    return getErrorDetail(error) ?? getErrorMessage(error);
  }

  function handleAppSessionRuntimeEvent(payload: AppSessionRuntimeEvent) {
    appSessionSnapshot.value = null;
    setAppSessionState(payload.phase, payload.statusText);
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
    const openingStatusText = "正在打开 Backend 会话";

    errorText.value = null;
    setAppSessionState("initializing", openingStatusText);
    diskDisplayPhase.value = "startup";

    try {
      appSessionSnapshot.value = await openAppSession();
      setAppSessionState("ready", openingStatusText);
      await ensureAppSessionReady();

      const initialSnapshot = await loadHomeDiskList({
        showLoading: false,
        preserveSnapshotOnError: true,
      });
      if (initialSnapshot === null) {
        setAppSessionFailureState(errorText.value ?? "加载磁盘运行态失败");
        return false;
      }

      diskDisplayPhase.value = "normal";
      await nextTick();

      setAppSessionState("ready", "正在执行自动挂载");
      await runInitialAutoMount(initialSnapshot);
      setAppSessionState("ready", appSessionSnapshot.value.stateText);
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
  }

  async function bootstrapHomePage() {
    loading.value = true;
    errorText.value = null;
    actionLoadingDiskIds.value = {};
    appSessionSnapshot.value = null;
    setAppSessionState("initializing", "正在恢复配置");
    diskDisplayPhase.value = "startup";
    pendingInitialAutoMountDiskIds.clear();
    initialAutoMountInitialized = false;
    initialAutoMountDrainInFlight = false;
    initialAutoMountDrainQueued = false;
    appSessionReadyNotified = false;

    try {
      await restoreClientState();
      await restoreClientTheme();

      setAppSessionState("initializing", "正在加载磁盘配置");
      const snapshot = await loadHomeDiskList({ showLoading: false });
      if (snapshot === null) {
        setAppSessionFailureState(errorText.value ?? "加载磁盘配置失败");
        loading.value = false;
        await ensureMainWindowReady();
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
    } finally {
      loading.value = false;
    }
  }

  async function retryOpenAppSessionFlow(): Promise<boolean> {
    pendingInitialAutoMountDiskIds.clear();
    initialAutoMountInitialized = false;
    initialAutoMountDrainQueued = false;
    actionLoadingDiskIds.value = {};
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
      await bootstrapHomePage();
    })();
  });

  onUnmounted(() => {
    stopNetworkRuntimeListener?.();
    stopNetworkRuntimeListener = null;
    stopAppSessionRuntimeListener?.();
    stopAppSessionRuntimeListener = null;
  });

  return {
    actionLoadingDiskIds,
    clientTheme,
    diskDisplayPhase,
    errorText,
    finishAction,
    handleMountDisk,
    loadHomeDiskList,
    loading,
    maxDiskCount,
    mountedCount,
    retryOpenAppSessionFlow,
    runtimeDisks,
    startAction,
    appSessionPhase,
    appSessionSnapshot,
    appSessionStatusText,
  };
}
