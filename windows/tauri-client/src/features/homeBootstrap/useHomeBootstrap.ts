import { nextTick, onMounted } from "vue";
import { restoreClientState } from "../../shared/api/appSessionClient";
import { getErrorMessage } from "../../shared/errors/apiError";
import { useClientTheme } from "../theme/useClientTheme";
import { useAppSessionStartup } from "./useAppSessionStartup";
import { useHomeDiskCatalog } from "./useHomeDiskCatalog";

export function useHomeBootstrap() {
  const theme = useClientTheme();
  const catalog = useHomeDiskCatalog();
  const startup = useAppSessionStartup();

  async function runOpenAppSessionFlow(): Promise<boolean> {
    catalog.clearError();
    try {
      const session = await startup.openAndNotifySession();
      const initialSnapshot = await catalog.loadHomeDiskList({
        showLoading: false,
        preserveSnapshotOnError: true,
      });
      if (initialSnapshot === null) {
        startup.setFailed(catalog.errorText.value ?? "加载磁盘运行态失败");
        return false;
      }

      startup.setNormalDisplay();
      await nextTick();
      startup.setReady(session.stateText);
      return true;
    } catch (error) {
      startup.setFailedFromError(error);
      catalog.errorText.value = getErrorMessage(error);
      return false;
    }
  }

  async function bootstrapHomePage(): Promise<void> {
    catalog.beginBootstrap();
    startup.resetForBootstrap();

    try {
      await restoreClientState();
      await theme.restoreClientTheme();

      startup.setInitializing("正在加载磁盘配置");
      const snapshot = await catalog.loadHomeDiskList({ showLoading: false });
      if (snapshot === null) {
        startup.setFailed(catalog.errorText.value ?? "加载磁盘配置失败");
        catalog.setLoading(false);
        await startup.ensureMainWindowReady();
        return;
      }

      catalog.setLoading(false);
      await startup.ensureMainWindowReady();

      await runOpenAppSessionFlow();
    } catch (error) {
      startup.setFailedFromError(error);
      catalog.errorText.value = getErrorMessage(error);
      await startup.ensureMainWindowReady();
    } finally {
      catalog.setLoading(false);
    }
  }

  async function retryOpenAppSessionFlow(): Promise<boolean> {
    catalog.resetActions();
    return runOpenAppSessionFlow();
  }

  onMounted(() => {
    void (async () => {
      await Promise.all([
        startup.ensureRuntimeListener(),
        catalog.ensureNetworkRuntimeListener(),
      ]);
      await bootstrapHomePage();
    })();
  });

  return {
    actionLoadingDiskIds: catalog.actionLoadingDiskIds,
    appSessionPhase: startup.appSessionPhase,
    appSessionSnapshot: startup.appSessionSnapshot,
    appSessionStatusText: startup.appSessionStatusText,
    changeClientTheme: theme.changeClientTheme,
    clientTheme: theme.clientTheme,
    diskDisplayPhase: startup.diskDisplayPhase,
    errorText: catalog.errorText,
    finishAction: catalog.finishAction,
    handleMountDisk: catalog.handleMountDisk,
    loadHomeDiskList: catalog.loadHomeDiskList,
    loading: catalog.loading,
    maxDiskCount: catalog.maxDiskCount,
    mountedCount: catalog.mountedCount,
    retryOpenAppSessionFlow,
    runtimeDisks: catalog.runtimeDisks,
    startAction: catalog.startAction,
  };
}
