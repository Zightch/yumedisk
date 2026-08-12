<script setup lang="ts">
import { ElAlert, ElButton, ElTag } from "element-plus";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import { computed, onBeforeUnmount, ref, watch } from "vue";
import type {
  DiagnosticState,
  DiagnosticStatus,
} from "../../entities/diagnostics/model";
import {
  queryDiagnosticStatus,
  startDiagnostics,
  stopDiagnostics,
} from "../../shared/api/diagnosticsClient";

const props = defineProps<{
  active: boolean;
}>();

const status = ref<DiagnosticStatus | null>(null);
const queryPending = ref(false);
const commandPending = ref(false);
const commandError = ref<string | null>(null);
let unlistenStatusChanged: UnlistenFn | null = null;

void listen("diagnostic-status-changed", () => {
  if (props.active && !commandPending.value) {
    void refreshStatus();
  }
}).then((unlisten) => {
  unlistenStatusChanged = unlisten;
});

onBeforeUnmount(() => {
  unlistenStatusChanged?.();
  unlistenStatusChanged = null;
});

const stateLabels: Record<DiagnosticState, string> = {
  stopped: "未运行",
  starting: "正在启动",
  running: "正在生成",
  stopping: "正在关闭",
  failed: "异常",
};

const stateLabel = computed(() =>
  status.value ? stateLabels[status.value.state] : "正在读取",
);
const stateTagType = computed<"info" | "primary" | "success" | "warning" | "danger">(
  () => {
    switch (status.value?.state) {
      case "running":
        return "success";
      case "starting":
      case "stopping":
        return "warning";
      case "failed":
        return "danger";
      case "stopped":
      default:
        return "info";
    }
  },
);
const displayedDirectory = computed(
  () => status.value?.sessionDirectory || status.value?.logRoot || "未获取",
);
const displayedStartTime = computed(() => {
  const startedAt = status.value?.startedAtUnixMs;
  if (startedAt == null) {
    return "尚未开始";
  }
  const value = new Date(startedAt);
  return Number.isNaN(value.getTime())
    ? "未获取"
    : value.toLocaleString("zh-CN", { hour12: false });
});
const failureMessage = computed(
  () => commandError.value || status.value?.failureMessage || null,
);
const shouldStop = computed(
  () =>
    status.value?.canStop === true ||
    status.value?.state === "running" ||
    status.value?.state === "stopping",
);
const actionLabel = computed(() =>
  shouldStop.value ? "关闭生成日志" : "开始生成日志",
);
const actionDisabled = computed(() => {
  if (!status.value || queryPending.value || commandPending.value || status.value.busy) {
    return true;
  }
  return shouldStop.value ? !status.value.canStop : !status.value.canStart;
});

watch(
  () => props.active,
  (active) => {
    if (active) {
      void refreshStatus();
    }
  },
  { immediate: true },
);

async function refreshStatus() {
  queryPending.value = true;
  commandError.value = null;
  try {
    status.value = await queryDiagnosticStatus();
  } catch (error) {
    status.value = null;
    commandError.value = resolveErrorMessage(error);
  } finally {
    queryPending.value = false;
  }
}

async function handleAction() {
  if (actionDisabled.value || !status.value) {
    return;
  }

  const stop = status.value.canStop;
  commandPending.value = true;
  commandError.value = null;
  try {
    status.value = stop ? await stopDiagnostics() : await startDiagnostics();
  } catch (error) {
    commandError.value = resolveErrorMessage(error);
    try {
      status.value = await queryDiagnosticStatus();
    } catch {
      status.value = null;
    }
  } finally {
    commandPending.value = false;
  }
}

function resolveErrorMessage(error: unknown): string {
  if (error && typeof error === "object") {
    const message = Reflect.get(error, "message");
    if (typeof message === "string" && message.length > 0) {
      return message;
    }
    const detail = Reflect.get(error, "detail");
    if (typeof detail === "string" && detail.length > 0) {
      return detail;
    }
  }
  if (typeof error === "string" && error.length > 0) {
    return error;
  }
  return "诊断状态不可用";
}
</script>

<template>
  <div class="settings-diagnostic">
    <div class="settings-diagnostic__toolbar">
      <div class="settings-diagnostic__state">
        <span class="settings-option-label">状态</span>
        <ElTag :type="stateTagType" effect="plain">
          {{ stateLabel }}
        </ElTag>
      </div>

      <ElButton
        :type="shouldStop ? undefined : 'primary'"
        :loading="commandPending"
        :disabled="actionDisabled"
        @click="handleAction"
      >
        {{ actionLabel }}
      </ElButton>
    </div>

    <div class="settings-list">
      <div class="settings-list-item">
        <span class="settings-list-item__label">开始时间</span>
        <span class="settings-list-item__value">{{ displayedStartTime }}</span>
      </div>
      <div class="settings-list-item settings-list-item--directory">
        <span class="settings-list-item__label">日志目录</span>
        <span class="settings-list-item__value">{{ displayedDirectory }}</span>
      </div>
    </div>

    <ElAlert
      v-if="failureMessage"
      :title="failureMessage"
      type="error"
      show-icon
      :closable="false"
    />
  </div>
</template>
