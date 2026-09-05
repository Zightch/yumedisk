<script setup lang="ts">
import { ElMessage } from "element-plus";
import { computed, ref } from "vue";
import BrowserImportPreviewStack from "../../features/browserImportPreview/BrowserImportPreviewStack.vue";
import { useBrowserImportPreviewFlow } from "../../features/browserImportPreview/useBrowserImportPreviewFlow";
import type { HomeDiskListItem } from "../../entities/disk/model";
import CreateFileDiskDialog from "../../features/createFileDisk/CreateFileDiskDialog.vue";
import CreateMemoryDiskDialog from "../../features/createMemoryDisk/CreateMemoryDiskDialog.vue";
import { useEjectDiskFlow } from "../../features/ejectDisk/useEjectDiskFlow";
import EditDiskDialog from "../../features/editDisk/EditDiskDialog.vue";
import { mapHomeDiskDisplayItems } from "../../features/homeBootstrap/homeDisplayMapper";
import { useHomeBootstrap } from "../../features/homeBootstrap/useHomeBootstrap";
import { useRemoveDiskFlow } from "../../features/removeDisk/useRemoveDiskFlow";
import AppSessionStatusDialog from "../../features/appSessionStatus/AppSessionStatusDialog.vue";
import CreateNetworkDiskDialog from "../../features/createNetworkDisk/CreateNetworkDiskDialog.vue";
import { DEFAULT_THEME, applyTheme, type AppTheme } from "../../shared/theme/theme";
import { getErrorMessage } from "../../shared/api/appSessionClient";
import AppHeader from "../../widgets/AppHeader/AppHeader.vue";
import DiskListPanel from "../../widgets/DiskListPanel/DiskListPanel.vue";
import SettingsPage from "../../widgets/SettingsPage/SettingsPage.vue";
const memoryCreateVisible = ref(false);
const fileCreateVisible = ref(false);
const networkCreateVisible = ref(false);
const editDiskVisible = ref(false);
const settingsVisible = ref(false);
const appSessionStatusVisible = ref(false);
const editingDisk = ref<HomeDiskListItem | null>(null);
const currentTheme = ref<AppTheme>({ ...DEFAULT_THEME });

const {
  actionLoadingPreviewId,
  actionLoadingKind,
  confirmTopPreview,
  dismissTopPreview,
  previewEntries,
} = useBrowserImportPreviewFlow();

const {
  actionLoadingDiskId,
  autoMountCount,
  diskDisplayPhase,
  errorText,
  handleMountDisk: runMountDisk,
  handleRescanRuntimeDisks: runRescanRuntimeDisks,
  loadHomeDiskList,
  loading,
  rescanLoading,
  retryOpenAppSessionFlow,
  runtimeDisks,
  appSessionPhase,
  appSessionStatusText,
} = useHomeBootstrap();

const displayDisks = computed(() => mapHomeDiskDisplayItems(runtimeDisks.value, {
  appSessionPhase: appSessionPhase.value,
  diskDisplayPhase: diskDisplayPhase.value,
}));
const interactionDisabled = computed(() => appSessionPhase.value !== "ready");
const rescanDisabled = computed(() => appSessionPhase.value !== "ready" || rescanLoading.value);
const { removeDisk } = useRemoveDiskFlow({
  actionLoadingDiskId,
  loadHomeDiskList,
});
const { handleEjectDisk } = useEjectDiskFlow({
  actionLoadingDiskId,
  interactionDisabled,
  loadHomeDiskList,
  runtimeDisks,
});

function handleOpenMemoryCreate() {
  if (interactionDisabled.value) {
    return;
  }

  memoryCreateVisible.value = true;
}

function handleOpenFileCreate() {
  if (interactionDisabled.value) {
    return;
  }

  fileCreateVisible.value = true;
}

function handleOpenNetworkCreate() {
  if (interactionDisabled.value) {
    return;
  }

  networkCreateVisible.value = true;
}

function handleOpenSettings() {
  settingsVisible.value = true;
}

function handleOpenAppSessionStatus() {
  appSessionStatusVisible.value = true;
}

async function handleMemoryDiskCreated() {
  await loadHomeDiskList();
}

async function handleFileDiskCreated() {
  await loadHomeDiskList();
}

async function handleNetworkDiskCreated() {
  await loadHomeDiskList();
}

function handleEditDisk(localDiskId: string) {
  if (interactionDisabled.value) {
    return;
  }

  const disk = runtimeDisks.value.find((item) => item.localDiskId === localDiskId) ?? null;
  if (disk === null) {
    ElMessage.error("磁盘不存在");
    return;
  }

  editingDisk.value = disk;
  editDiskVisible.value = true;
}

async function handleDiskUpdated() {
  editingDisk.value = null;
  await loadHomeDiskList();
}

async function handleMountDisk(
  localDiskId: string,
  options: { silentSuccess?: boolean } = {},
) {
  if (interactionDisabled.value) {
    return;
  }

  const { ok, errorText: message } = await runMountDisk(localDiskId, options);

  if (ok) {
    if (!options.silentSuccess) {
      ElMessage.success("磁盘已挂载");
    }
    return;
  }

  if (message) {
    ElMessage.error(message);
  }
}

async function handleDeleteDisk(localDiskId: string) {
  if (interactionDisabled.value) {
    return;
  }

  const disk = runtimeDisks.value.find((item) => item.localDiskId === localDiskId) ?? null;
  if (disk === null) {
    ElMessage.error("磁盘不存在");
    return;
  }

  await removeDisk(disk);
}

async function handleRescanRuntimeDisks() {
  if (rescanDisabled.value) {
    return;
  }

  try {
    const snapshot = await runRescanRuntimeDisks();
    if (snapshot === null) {
      if (errorText.value) {
        ElMessage.error(errorText.value);
      }
      return;
    }

    ElMessage.success("已提交重扫");
  } catch (error) {
    errorText.value = getErrorMessage(error);
    ElMessage.error(errorText.value);
  }
}

async function handleRetryAppSession() {
  await retryOpenAppSessionFlow();
}

function handleThemeChanged(theme: AppTheme) {
  currentTheme.value = theme;
  applyTheme(theme);
}

async function handleDismissBrowserImportPreview() {
  try {
    await dismissTopPreview();
  } catch (error) {
    ElMessage.error(getErrorMessage(error));
  }
}

async function handleConfirmBrowserImportPreview() {
  try {
    await confirmTopPreview();
  } catch (error) {
    ElMessage.error(getErrorMessage(error));
  }
}
</script>

<template>
  <el-container class="app-shell home-page" direction="vertical">
    <el-header class="home-page__header" height="auto">
      <AppHeader
        :app-session-phase="appSessionPhase"
        :interaction-disabled="interactionDisabled"
        @open-app-session-status="handleOpenAppSessionStatus"
        @open-settings="handleOpenSettings"
        @open-memory-create="handleOpenMemoryCreate"
        @open-file-create="handleOpenFileCreate"
        @open-network-create="handleOpenNetworkCreate"
      />
    </el-header>

    <el-main class="home-page__main">
      <DiskListPanel
        :disks="displayDisks"
        :auto-mount-count="autoMountCount"
        :loading="loading"
        :rescan-loading="rescanLoading"
        :rescan-disabled="rescanDisabled"
        :interaction-disabled="interactionDisabled"
        :error-text="errorText"
        :action-loading-disk-id="actionLoadingDiskId"
        @rescan="handleRescanRuntimeDisks"
        @mount="handleMountDisk"
        @eject="handleEjectDisk"
        @edit="handleEditDisk"
        @delete="handleDeleteDisk"
      />
    </el-main>
  </el-container>

  <SettingsPage
    v-model="settingsVisible"
    :theme="currentTheme"
    @update:theme="handleThemeChanged"
  />
  <AppSessionStatusDialog
    v-model="appSessionStatusVisible"
    :app-session-phase="appSessionPhase"
    :app-session-status-text="appSessionStatusText"
    @retry="handleRetryAppSession"
  />
  <CreateMemoryDiskDialog
    v-model="memoryCreateVisible"
    :interaction-locked="interactionDisabled"
    @created="handleMemoryDiskCreated"
  />
  <CreateFileDiskDialog
    v-model="fileCreateVisible"
    :interaction-locked="interactionDisabled"
    @created="handleFileDiskCreated"
  />
  <CreateNetworkDiskDialog
    v-model="networkCreateVisible"
    :interaction-locked="interactionDisabled"
    @created="handleNetworkDiskCreated"
  />
  <EditDiskDialog
    v-model="editDiskVisible"
    :disk="editingDisk"
    :interaction-locked="interactionDisabled"
    @updated="handleDiskUpdated"
  />
  <BrowserImportPreviewStack
    :entries="previewEntries"
    :action-loading-preview-id="actionLoadingPreviewId"
    :action-loading-kind="actionLoadingKind"
    @cancel="handleDismissBrowserImportPreview"
    @confirm="handleConfirmBrowserImportPreview"
  />
</template>
