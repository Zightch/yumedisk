<script setup lang="ts">
import { Close } from "@element-plus/icons-vue";
import { computed } from "vue";
import type { BrowserImportPreviewStackEntry } from "../../entities/browserImportPreview/model";

const props = defineProps<{
  entries: BrowserImportPreviewStackEntry[];
  actionLoadingPreviewId: number | null;
}>();

const emit = defineEmits<{
  cancel: [];
  confirm: [];
}>();

const topPreviewId = computed<number | null>(() => {
  if (props.entries.length === 0) {
    return null;
  }
  return props.entries[props.entries.length - 1]?.previewId ?? null;
});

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
        <header class="browser-import-preview__header">
          <div class="browser-import-preview__heading">
            <span class="browser-import-preview__eyebrow">YumeDisk URI Preview</span>
            <h3 class="browser-import-preview__title">浏览器导入预览</h3>
          </div>

          <div class="browser-import-preview__header-meta">
            <span class="browser-import-preview__stack-badge">
              {{ index + 1 }} / {{ entries.length }}
            </span>
            <el-button
              class="browser-import-preview__close"
              text
              circle
              aria-label="关闭预览"
              :disabled="!isTopLayer(index) || actionLoadingPreviewId === topPreviewId"
              @click="emit('cancel')"
            >
              <el-icon>
                <Close />
              </el-icon>
            </el-button>
          </div>
        </header>

        <div class="browser-import-preview__body">
          <p class="browser-import-preview__summary">
            当前只展示入口返回信息，不会写入配置，也不会消费 token。
          </p>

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
            <div class="browser-import-preview__field browser-import-preview__field--wide">
              <dt>Consume URL</dt>
              <dd class="browser-import-preview__mono">{{ entry.consumeUrl }}</dd>
            </div>
            <div class="browser-import-preview__field browser-import-preview__field--wide">
              <dt>Entry URL</dt>
              <dd class="browser-import-preview__mono">{{ entry.entryUrl }}</dd>
            </div>
            <div class="browser-import-preview__field browser-import-preview__field--wide">
              <dt>Source URI</dt>
              <dd class="browser-import-preview__mono">{{ entry.sourceUri }}</dd>
            </div>
          </dl>
        </div>

        <footer class="browser-import-preview__footer">
          <el-button
            class="app-dialog__button app-dialog__button--secondary"
            :disabled="!isTopLayer(index)"
            :loading="isTopLayer(index) && actionLoadingPreviewId === entry.previewId"
            @click="emit('cancel')"
          >
            取消
          </el-button>
          <el-button
            class="app-dialog__button"
            :disabled="!isTopLayer(index)"
            :loading="isTopLayer(index) && actionLoadingPreviewId === entry.previewId"
            @click="emit('confirm')"
          >
            确认
          </el-button>
        </footer>
      </section>
    </article>
  </div>
</template>
