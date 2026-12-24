<script setup lang="ts">
import { RefreshRight } from "@element-plus/icons-vue";
import { computed } from "vue";
import type { HomeDiskListItem } from "../../entities/disk/model";
import DiskCard from "../DiskCard/DiskCard.vue";

const props = defineProps<{
  disks: HomeDiskListItem[];
  mountedCount: number;
  maxDiskCount: number;
  loading: boolean;
  retryInvalidLoading: boolean;
  retryInvalidDisabled: boolean;
  interactionDisabled: boolean;
  errorText: string | null;
  actionLoadingDiskIds: Record<string, true>;
}>();

const emit = defineEmits<{
  retryInvalid: [];
  mount: [localDiskId: string];
  eject: [localDiskId: string];
  stopSync: [localDiskId: string];
  delete: [localDiskId: string];
  edit: [localDiskId: string];
}>();

const diskCount = computed(() => props.disks.length);
</script>

<template>
  <section class="list-panel">
    <div class="list-panel__surface">
      <div class="list-panel__header">
        <div class="list-panel__title-group">
          <h2 class="list-panel__title">磁盘列表</h2>
          <span class="list-panel__count">{{ diskCount }}</span>
        </div>

        <div class="list-panel__meta">
          <el-button
            class="list-panel__retry-invalid"
            text
            aria-label="重试无效网络盘"
            title="重试无效网络盘"
            :icon="RefreshRight"
            :loading="retryInvalidLoading"
            :disabled="retryInvalidDisabled"
            @click="emit('retryInvalid')"
          />

          <div class="list-panel__summary">
            <span class="list-panel__summary-label">已挂载</span>
            <span class="list-panel__summary-value">{{ mountedCount }} / {{ maxDiskCount }}</span>
          </div>
        </div>
      </div>

      <div class="list-panel__viewport">
        <el-scrollbar class="list-panel__scroll">
          <div v-if="loading" class="list-panel__content list-panel__loading">
            <el-skeleton :rows="3" animated />
            <el-skeleton :rows="3" animated />
          </div>

          <div v-else-if="disks.length > 0" class="list-panel__content">
            <DiskCard
              v-for="disk in disks"
              :key="disk.localDiskId"
              :disk="disk"
              :action-loading="!!actionLoadingDiskIds[disk.localDiskId]"
              :interaction-disabled="interactionDisabled"
              @mount="emit('mount', $event)"
              @eject="emit('eject', $event)"
              @stop-sync="emit('stopSync', $event)"
              @edit="emit('edit', $event)"
              @delete="emit('delete', $event)"
            />
          </div>

          <el-alert
            v-else-if="errorText"
            class="list-panel__error"
            :title="errorText"
            type="error"
            :closable="false"
            show-icon
          />

          <el-empty
            v-else
            class="list-panel__empty"
            description="当前还没有磁盘配置"
            :image-size="0"
          />
        </el-scrollbar>
      </div>
    </div>
  </section>
</template>
