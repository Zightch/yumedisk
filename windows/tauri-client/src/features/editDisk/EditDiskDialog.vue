<script setup lang="ts">
import { ElMessage } from "element-plus";
import { computed, reactive, ref, watch } from "vue";
import type { HomeDiskListItem, UpdateDiskRequest } from "../../entities/disk/model";
import { updateDisk } from "../../shared/api/diskClient";
import { getErrorMessage } from "../../shared/api/appSessionClient";

interface EditDiskFormModel {
  diskName: string;
  autoMount: boolean;
  configuredReadOnly: boolean;
  cacheEnabled: boolean;
  compressionEnabled: boolean;
}

const props = defineProps<{
  modelValue: boolean;
  disk: HomeDiskListItem | null;
  interactionLocked: boolean;
}>();

const emit = defineEmits<{
  "update:modelValue": [value: boolean];
  updated: [];
}>();

const dialogVisible = computed({
  get: () => props.modelValue,
  set: (value: boolean) => emit("update:modelValue", value),
});

const submitting = ref(false);
const errorText = ref<string | null>(null);
const form = reactive<EditDiskFormModel>({
  diskName: "",
  autoMount: false,
  configuredReadOnly: false,
  cacheEnabled: false,
  compressionEnabled: false,
});

const isNetworkDisk = computed(() => props.disk?.media.kind === "network");
const isReadOnlyLocked = computed(() => props.disk?.sourceReadOnly ?? false);
const isEffectiveReadOnly = computed(() => isReadOnlyLocked.value || form.configuredReadOnly);
const isCacheLockedByMount = computed(() => props.disk?.status === "mounted");
const isCacheLocked = computed(
  () =>
    props.interactionLocked ||
    !isNetworkDisk.value ||
    isEffectiveReadOnly.value ||
    isCacheLockedByMount.value,
);
const displayReadOnly = computed({
  get: () => form.configuredReadOnly || isReadOnlyLocked.value,
  set: (value: boolean) => {
    if (isReadOnlyLocked.value) {
      return;
    }
    form.configuredReadOnly = value;
  },
});
const displayCacheEnabled = computed({
  get: () => {
    if (!isNetworkDisk.value || isEffectiveReadOnly.value) {
      return false;
    }
    return form.cacheEnabled;
  },
  set: (value: boolean) => {
    if (!isNetworkDisk.value || isEffectiveReadOnly.value) {
      return;
    }
    form.cacheEnabled = value;
  },
});

watch(
  () => [props.modelValue, props.disk] as const,
  ([visible, disk]) => {
    if (!visible || disk === null) {
      return;
    }

    form.diskName = disk.diskName;
    form.autoMount = disk.autoMount;
    form.configuredReadOnly = disk.configuredReadOnly;
    form.cacheEnabled =
      disk.media.kind === "network" && !disk.sourceReadOnly && !disk.configuredReadOnly
        ? disk.media.cacheEnabled
        : false;
    form.compressionEnabled = disk.media.kind === "network" ? disk.media.compressionEnabled : false;
    errorText.value = null;
  },
  { immediate: true },
);

watch(
  () => isEffectiveReadOnly.value,
  (value) => {
    if (value) {
      form.cacheEnabled = false;
    }
  },
);

function handleCancel() {
  dialogVisible.value = false;
}

function validateRequest(): string | null {
  if (props.disk === null) {
    return "磁盘不存在";
  }

  if (form.diskName.trim().length === 0) {
    return "磁盘名称不能为空";
  }

  return null;
}

async function handleSubmit() {
  if (props.interactionLocked) {
    return;
  }

  errorText.value = validateRequest();
  if (errorText.value || props.disk === null) {
    return;
  }

  const request: UpdateDiskRequest = {
    localDiskId: props.disk.localDiskId,
    diskName: form.diskName.trim(),
    autoMount: form.autoMount,
    configuredReadOnly: form.configuredReadOnly,
  };
  if (props.disk.media.kind === "network") {
    request.cacheEnabled = isEffectiveReadOnly.value ? false : form.cacheEnabled;
    request.compressionEnabled = form.compressionEnabled;
  }

  submitting.value = true;

  try {
    await updateDisk(request);
    ElMessage.success("磁盘配置已更新");
    emit("updated");
    dialogVisible.value = false;
  } catch (error) {
    errorText.value = getErrorMessage(error);
  } finally {
    submitting.value = false;
  }
}
</script>

<template>
  <el-dialog
    v-model="dialogVisible"
    class="app-dialog app-dialog--edit"
    modal-class="app-dialog-overlay"
    transition="app-dialog-slide-horizontal"
    width="392px"
    align-center
    :show-close="false"
  >
    <template #header>
      <div class="app-dialog__header">
        <h3 class="app-dialog__title">编辑磁盘</h3>
        <el-button class="app-dialog__close" text circle aria-label="关闭" @click="handleCancel">
          ×
        </el-button>
      </div>
    </template>

    <div class="app-dialog__content">
      <el-form class="app-dialog-form" label-position="top">
        <el-form-item label="名称">
          <el-input v-model="form.diskName" placeholder="输入磁盘名称" :disabled="interactionLocked" />
        </el-form-item>

        <el-form-item class="app-dialog-form__switch" label="启动自动挂载">
          <el-switch v-model="form.autoMount" :disabled="interactionLocked" />
        </el-form-item>

        <el-form-item class="app-dialog-form__switch" label="只读">
          <el-switch v-model="displayReadOnly" :disabled="isReadOnlyLocked || interactionLocked" />
        </el-form-item>

        <template v-if="isNetworkDisk">
          <el-form-item class="app-dialog-form__switch" label="缓存">
            <el-switch v-model="displayCacheEnabled" :disabled="isCacheLocked" />
          </el-form-item>

          <el-form-item class="app-dialog-form__switch" label="压缩">
            <el-switch v-model="form.compressionEnabled" :disabled="interactionLocked" />
          </el-form-item>
        </template>

        <p v-if="isReadOnlyLocked" class="app-dialog__hint">
          源介质当前为只读，不能修改只读选项。
        </p>
        <p v-if="isNetworkDisk && isReadOnlyLocked" class="app-dialog__hint">
          源介质当前为只读，缓存选项固定关闭。
        </p>
        <p v-else-if="isNetworkDisk && form.configuredReadOnly" class="app-dialog__hint">
          只读已开启，缓存选项固定关闭。
        </p>
        <p v-else-if="isNetworkDisk && isCacheLockedByMount" class="app-dialog__hint">
          网络盘已挂载，缓存选项需在未挂载或无效时修改。
        </p>
      </el-form>

      <el-alert
        v-if="errorText"
        class="app-dialog__alert"
        :title="errorText"
        type="error"
        :closable="false"
        show-icon
      />
    </div>

    <template #footer>
      <div class="app-dialog__footer">
        <el-button class="app-dialog__button app-dialog__button--secondary" @click="handleCancel">
          取消
        </el-button>
        <el-button
          class="app-dialog__button"
          type="primary"
          :loading="submitting"
          :disabled="interactionLocked"
          @click="handleSubmit"
        >
          保存
        </el-button>
      </div>
    </template>
  </el-dialog>
</template>
