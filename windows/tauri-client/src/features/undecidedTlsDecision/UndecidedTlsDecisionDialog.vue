<script setup lang="ts">
const props = defineProps<{
  visible: boolean;
  serverAddrs: string[];
  decisions: Record<string, boolean>;
  submitting: boolean;
  errorText: string | null;
}>();

const emit = defineEmits<{
  updateDecision: [serverAddr: string, requireTls: boolean];
  confirm: [];
}>();

function resolveDecision(serverAddr: string): boolean {
  return props.decisions[serverAddr] ?? true;
}
</script>

<template>
  <el-dialog
    :model-value="visible"
    class="undecided-tls-dialog"
    modal-class="app-dialog-overlay"
    align-center
    :show-close="false"
    :close-on-click-modal="false"
    :close-on-press-escape="false"
  >
    <template #header>
      <div class="undecided-tls-dialog__title">请决定如下服务器的强制TLS策略</div>
    </template>

    <div class="undecided-tls-dialog__body">
      <el-scrollbar class="undecided-tls-dialog__scrollbar">
        <div class="undecided-tls-dialog__list">
          <div
            v-for="serverAddr in serverAddrs"
            :key="serverAddr"
            class="undecided-tls-dialog__row"
          >
            <span class="undecided-tls-dialog__server-addr">{{ serverAddr }}</span>
            <el-switch
              :model-value="resolveDecision(serverAddr)"
              :disabled="submitting"
              @update:model-value="emit('updateDecision', serverAddr, $event)"
            />
          </div>
        </div>
      </el-scrollbar>

      <el-alert
        v-if="errorText"
        class="undecided-tls-dialog__alert"
        :title="errorText"
        type="error"
        :closable="false"
        show-icon
      />

      <div class="undecided-tls-dialog__footer">
        <el-button
          class="app-dialog__button"
          type="primary"
          :loading="submitting"
          @click="emit('confirm')"
        >
          确定
        </el-button>
      </div>
    </div>
  </el-dialog>
</template>

<style scoped>
:deep(.undecided-tls-dialog.el-dialog) {
  width: min(calc(100vw - 32px), 480px);
  margin: 0 !important;
  overflow: hidden;
}

:deep(.undecided-tls-dialog .el-dialog__header) {
  margin: 0;
  padding: 14px 16px 12px;
  border-bottom: 1px solid var(--border-soft);
}

:deep(.undecided-tls-dialog .el-dialog__body) {
  padding: 0;
}

.undecided-tls-dialog__title {
  margin: 0;
  color: var(--text-primary);
  font-size: 14px;
  font-weight: 400;
  line-height: 1.4;
}

.undecided-tls-dialog__body {
  display: flex;
  flex-direction: column;
  min-height: 0;
}

.undecided-tls-dialog__scrollbar {
  max-height: min(40vh, 280px);
}

.undecided-tls-dialog__list {
  display: flex;
  flex-direction: column;
  padding: 8px 16px;
}

.undecided-tls-dialog__row {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  min-height: 44px;
}

.undecided-tls-dialog__server-addr {
  min-width: 0;
  flex: 1 1 auto;
  color: var(--text-primary);
  font-size: 13px;
  line-height: 1.4;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.undecided-tls-dialog__alert {
  margin: 0 16px 12px;
}

.undecided-tls-dialog__footer {
  display: flex;
  justify-content: flex-end;
  padding: 12px 16px;
  border-top: 1px solid var(--border-soft);
}
</style>
