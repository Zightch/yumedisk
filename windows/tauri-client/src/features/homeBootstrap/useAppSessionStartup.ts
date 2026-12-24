import { listen } from "@tauri-apps/api/event";
import { nextTick, onMounted, onUnmounted, ref } from "vue";
import type {
  AppSessionPhase,
  AppSessionRuntimeEvent,
  AppSessionSnapshot,
} from "../../entities/appSession/model";
import {
  notifyAppSessionReady,
  notifyMainWindowReady,
  openAppSession,
} from "../../shared/api/appSessionClient";
import { getErrorDetail, getErrorMessage } from "../../shared/errors/apiError";
import type { HomeDiskDisplayPhase } from "./homeDisplayMapper";

export function useAppSessionStartup() {
  const appSessionPhase = ref<AppSessionPhase>("initializing");
  const appSessionStatusText = ref<string | null>("正在恢复配置");
  const diskDisplayPhase = ref<HomeDiskDisplayPhase>("startup");
  const appSessionSnapshot = ref<AppSessionSnapshot | null>(null);
  let stopAppSessionRuntimeListener: (() => void) | null = null;
  let runtimeListenerReady: Promise<void> | null = null;
  let mainWindowReadyNotified = false;
  let appSessionReadyNotified = false;

  function setState(phase: AppSessionPhase, statusText: string | null): void {
    appSessionPhase.value = phase;
    appSessionStatusText.value = statusText;
  }

  function resetForBootstrap(): void {
    appSessionSnapshot.value = null;
    appSessionReadyNotified = false;
    diskDisplayPhase.value = "startup";
    setState("initializing", "正在恢复配置");
  }

  function setInitializing(statusText: string): void {
    appSessionSnapshot.value = null;
    diskDisplayPhase.value = "startup";
    setState("initializing", statusText);
  }

  function setReady(statusText: string): void {
    setState("ready", statusText);
  }

  function setNormalDisplay(): void {
    diskDisplayPhase.value = "normal";
  }

  function setFailed(statusText: string): void {
    appSessionSnapshot.value = null;
    diskDisplayPhase.value = "startup";
    setState("failed", statusText);
  }

  function setFailedFromError(error: unknown): void {
    setFailed(getErrorDetail(error) ?? getErrorMessage(error));
  }

  async function ensureMainWindowReady(): Promise<void> {
    if (mainWindowReadyNotified) {
      return;
    }

    await nextTick();
    await notifyMainWindowReady();
    mainWindowReadyNotified = true;
  }

  async function ensureAppSessionReady(): Promise<void> {
    if (appSessionReadyNotified) {
      return;
    }

    await notifyAppSessionReady();
    appSessionReadyNotified = true;
  }

  async function openAndNotifySession(): Promise<AppSessionSnapshot> {
    setInitializing("正在打开 Backend 会话");
    const snapshot = await openAppSession();
    appSessionSnapshot.value = snapshot;
    setReady("正在执行自动挂载");
    await ensureAppSessionReady();
    return snapshot;
  }

  function handleAppSessionRuntimeEvent(payload: AppSessionRuntimeEvent) {
    appSessionSnapshot.value = null;
    setState(payload.phase, payload.statusText);
    diskDisplayPhase.value = "startup";
  }

  function ensureRuntimeListener(): Promise<void> {
    if (runtimeListenerReady === null) {
      runtimeListenerReady = (async () => {
        stopAppSessionRuntimeListener = await listen<AppSessionRuntimeEvent>(
          "app-session-runtime-changed",
          (event) => {
            handleAppSessionRuntimeEvent(event.payload);
          },
        );
      })();
    }
    return runtimeListenerReady;
  }

  onMounted(() => {
    void ensureRuntimeListener();
  });

  onUnmounted(() => {
    stopAppSessionRuntimeListener?.();
    stopAppSessionRuntimeListener = null;
    runtimeListenerReady = null;
  });

  return {
    appSessionPhase,
    appSessionSnapshot,
    appSessionStatusText,
    diskDisplayPhase,
    ensureMainWindowReady,
    ensureRuntimeListener,
    openAndNotifySession,
    resetForBootstrap,
    setFailed,
    setFailedFromError,
    setInitializing,
    setNormalDisplay,
    setReady,
  };
}
