<script setup lang="ts">
import { ElMessage } from "element-plus";
import { computed, onMounted, reactive, ref, watch } from "vue";
import type {
  CreateMemoryDiskRequest,
  MemoryCreateKind,
  MemoryMediaKind,
} from "../../entities/disk/model";
import {
  createMemoryDisk,
  queryBackendDefaults,
} from "../../shared/api/diskClient";
import { getErrorMessage } from "../../shared/api/appSessionClient";
import { formatBytes } from "../../shared/format/formatBytes";

/* 兜底，正常由后端 query_backend_defaults 提供；仅当查询失败或字段缺失时使用。 */
const FALLBACK_MAX_DENSE_MEMORY_BYTES = 1024 * 1024 * 1024;
const MIB_BYTES = 1024 * 1024;

const maxDenseMemoryBytes = ref(FALLBACK_MAX_DENSE_MEMORY_BYTES);
let backendDefaultsRequest: Promise<void> | null = null;

function ensureBackendDefaultsLoaded(): void {
  if (backendDefaultsRequest !== null) {
    return;
  }

  backendDefaultsRequest = queryBackendDefaults()
    .then((defaults) => {
      const bytes = defaults.maxDenseMemoryBytes;
      if (typeof bytes === "number" && Number.isFinite(bytes) && bytes > 0) {
        maxDenseMemoryBytes.value = bytes;
      }
    })
    .catch(() => {
      // 下次打开对话框时重试，期间继续使用兜底值。
      backendDefaultsRequest = null;
    });
}

interface MemoryDiskFormModel {
  diskName: string;
  capacityMiB: number | null;
  requestedMemoryKind: MemoryCreateKind;
  autoMount: boolean;
}

const props = defineProps<{
  modelValue: boolean;
  interactionLocked: boolean;
}>();

const emit = defineEmits<{
  "update:modelValue": [value: boolean];
  created: [];
}>();

const dialogVisible = computed({
  get: () => props.modelValue,
  set: (value: boolean) => emit("update:modelValue", value),
});

const submitting = ref(false);
const errorText = ref<string | null>(null);
const form = reactive<MemoryDiskFormModel>({
  diskName: "",
  capacityMiB: 64,
  requestedMemoryKind: "auto",
  autoMount: false,
});

const resolvedMemoryKind = computed<MemoryMediaKind>(() => {
  const requested = form.requestedMemoryKind;
  if (requested !== "auto") {
    return requested;
  }
  return isWithinDenseMemoryLimit(form.capacityMiB ?? 0) ? "denseMem" : "sparseMem";
});

const showDenseMemoryWarning = computed(
  () =>
    resolvedMemoryKind.value === "denseMem" &&
    !isWithinDenseMemoryLimit(form.capacityMiB ?? 0),
);

const denseMemoryLimitText = computed(() => formatBytes(maxDenseMemoryBytes.value));

function isWithinDenseMemoryLimit(capacityMiB: number): boolean {
  return capacityMiB * MIB_BYTES <= maxDenseMemoryBytes.value;
}

watch(
  () => props.modelValue,
  (visible) => {
    if (visible) {
      resetForm();
      errorText.value = null;
      ensureBackendDefaultsLoaded();
    }
  },
);

onMounted(ensureBackendDefaultsLoaded);

function resetForm() {
  form.diskName = "";
  form.capacityMiB = 64;
  form.requestedMemoryKind = "auto";
  form.autoMount = false;
}

function handleCancel() {
  dialogVisible.value = false;
}

function validateRequest(): string | null {
  if (form.diskName.trim().length === 0) {
    return "磁盘名称不能为空";
  }

  if (
    form.capacityMiB === null ||
    !Number.isInteger(form.capacityMiB) ||
    form.capacityMiB <= 0
  ) {
    return "容量必须是大于 0 的 MiB 整数";
  }

  return null;
}

async function handleSubmit() {
  if (props.interactionLocked) {
    return;
  }

  errorText.value = validateRequest();
  if (errorText.value) {
    return;
  }

  const request: CreateMemoryDiskRequest = {
    diskName: form.diskName.trim(),
    capacityMiB: form.capacityMiB ?? 0,
    requestedMemoryKind: form.requestedMemoryKind,
    autoMount: form.autoMount,
  };

  submitting.value = true;

  try {
    await createMemoryDisk(request);
    ElMessage.success("内存盘已创建");
    emit("created");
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
    class="app-dialog app-dialog--memory"
    modal-class="app-dialog-overlay"
    transition="app-dialog-slide-horizontal"
    width="392px"
    align-center
    :show-close="false"
  >
    <template #header>
      <div class="app-dialog__header">
        <h3 class="app-dialog__title">创建内存盘</h3>
        <el-button class="app-dialog__close" text circle aria-label="关闭" @click="handleCancel">
          ×
        </el-button>
      </div>
    </template>

    <div class="app-dialog__body">
      <div class="app-dialog__viewport">
        <div class="app-dialog__content">
          <el-form class="app-dialog-form" label-position="top">
            <el-form-item label="名称">
              <el-input v-model="form.diskName" placeholder="输入磁盘名称" :disabled="interactionLocked" />
            </el-form-item>

            <el-form-item label="容量 (MiB)">
              <el-input-number
                v-model="form.capacityMiB"
                :min="1"
                :step="1"
                :precision="0"
                controls-position="right"
                :disabled="interactionLocked"
              />
            </el-form-item>

            <el-form-item label="介质选择">
              <el-radio-group
                v-model="form.requestedMemoryKind"
                class="app-dialog-chips"
                :disabled="interactionLocked"
              >
                <el-radio-button value="auto">自动</el-radio-button>
                <el-radio-button value="denseMem">稠密</el-radio-button>
                <el-radio-button value="sparseMem">稀疏</el-radio-button>
              </el-radio-group>
            </el-form-item>

            <el-form-item class="app-dialog-form__switch" label="启动自动挂载">
              <el-switch v-model="form.autoMount" :disabled="interactionLocked" />
            </el-form-item>
          </el-form>

          <el-alert
            v-if="showDenseMemoryWarning"
            class="app-dialog__alert"
            :title="`稠密盘会立即占用与容量相同的物理内存；超过 ${denseMemoryLimitText} 时可能导致系统内存被本程序全部用掉，从而造成系统性能下降，或者内存盘根本无法创建。`"
            type="warning"
            :closable="false"
            show-icon
          />

          <el-alert
            v-if="errorText"
            class="app-dialog__alert"
            :title="errorText"
            type="error"
            :closable="false"
            show-icon
          />

          <div class="app-dialog__footer app-dialog__footer--embedded">
            <el-button
              class="app-dialog__button app-dialog__button--secondary"
              @click="handleCancel"
            >
              取消
            </el-button>
            <el-button
              class="app-dialog__button"
              type="primary"
              :loading="submitting"
              :disabled="interactionLocked"
              @click="handleSubmit"
            >
              创建
            </el-button>
          </div>
        </div>
      </div>
    </div>
  </el-dialog>
</template>
