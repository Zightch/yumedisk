<script setup lang="ts">
import { Close } from "@element-plus/icons-vue";
import type { BrowserImportPreviewStackEntry } from "../../entities/browserImportPreview/model";

const CAPACITY_UNITS = ["B", "KB", "MB", "GB", "TB", "PB"] as const;

const props = defineProps<{
  entries: BrowserImportPreviewStackEntry[];
  actionLoadingPreviewId: number | null;
  actionLoadingKind: "cancel" | "confirm" | null;
}>();

const emit = defineEmits<{
  cancel: [];
  confirm: [];
}>();

function isTopLayer(index: number): boolean {
  return index === props.entries.length - 1;
}

function resolveLayerStyle(index: number): Record<string, string> {
  const depth = props.entries.length - 1 - index;
  return {
    "--browser-import-preview-depth": String(depth),
    zIndex: String(3000 + index),
  };
}

function isCommandLoading(
  entry: BrowserImportPreviewStackEntry,
  kind?: "cancel" | "confirm",
): boolean {
  if (props.actionLoadingPreviewId !== entry.previewId) {
    return false;
  }

  if (kind === undefined) {
    return true;
  }

  return props.actionLoadingKind === kind;
}

function formatCapacityText(entry: BrowserImportPreviewStackEntry): string {
  if (entry.capacityBytes === null) {
    return "获取中...";
  }

  if (entry.capacityBytes <= 0) {
    return "0 B";
  }

  let index = 0;
  let size = entry.capacityBytes;
  while (size >= 1024 && index < CAPACITY_UNITS.length - 1) {
    size /= 1024;
    index += 1;
  }

  const text = size >= 100 || index === 0 ? size.toFixed(0) : size.toFixed(1);
  return `${text} ${CAPACITY_UNITS[index]}`;
}

function formatReadOnlyText(entry: BrowserImportPreviewStackEntry): string {
  if (entry.readOnly === null) {
    return "获取中...";
  }

  return entry.readOnly ? "是" : "否";
}
</script>

<template>
  <div v-if="entries.length > 0" class="browser-import-preview">
    <div class="browser-import-preview__backdrop" />

    <article
      v-for="(entry, index) in entries"
      :key="entry.previewId"
      class="browser-import-preview__layer"
      :class="{
        'is-top': isTopLayer(index),
        'is-buried': !isTopLayer(index),
      }"
      :style="resolveLayerStyle(index)"
      :aria-hidden="!isTopLayer(index)"
    >
      <section class="browser-import-preview__card">
        <div class="browser-import-preview__topbar">
          <h3 class="browser-import-preview__title">导入确认</h3>
          <el-button
            class="browser-import-preview__close"
            text
            circle
            aria-label="关闭预览"
            :disabled="!isTopLayer(index) || isCommandLoading(entry)"
            @click="emit('cancel')"
          >
            <el-icon>
              <Close />
            </el-icon>
          </el-button>
        </div>

        <div class="browser-import-preview__body">
          <dl class="browser-import-preview__fields">
            <div class="browser-import-preview__field">
              <dt>显示名称</dt>
              <dd>{{ entry.displayName }}</dd>
            </div>
            <div class="browser-import-preview__field">
              <dt>服务器地址</dt>
              <dd>{{ entry.serverAddr }}</dd>
            </div>
            <div class="browser-import-preview__field">
              <dt>领盘码</dt>
              <dd class="browser-import-preview__claim-code">{{ entry.claimCode }}</dd>
            </div>
            <div class="browser-import-preview__field">
              <dt>容量</dt>
              <dd>{{ formatCapacityText(entry) }}</dd>
            </div>
            <div class="browser-import-preview__field">
              <dt>是否只读</dt>
              <dd>{{ formatReadOnlyText(entry) }}</dd>
            </div>
          </dl>
          <p v-if="entry.errorText" class="browser-import-preview__error">
            {{ entry.errorText }}
          </p>
        </div>

        <footer class="browser-import-preview__footer">
          <el-button
            class="app-dialog__button app-dialog__button--secondary"
            :disabled="!isTopLayer(index) || isCommandLoading(entry, 'confirm')"
            :loading="isTopLayer(index) && isCommandLoading(entry, 'cancel')"
            @click="emit('cancel')"
          >
            取消
          </el-button>
          <el-button
            class="app-dialog__button"
            :disabled="
              !isTopLayer(index) ||
              isCommandLoading(entry) ||
              entry.preparePhase !== 'ready'
            "
            :loading="
              isTopLayer(index) &&
              (entry.preparePhase === 'preparing' || isCommandLoading(entry, 'confirm'))
            "
            @click="emit('confirm')"
          >
            确认
          </el-button>
        </footer>
      </section>
    </article>
  </div>
</template>
