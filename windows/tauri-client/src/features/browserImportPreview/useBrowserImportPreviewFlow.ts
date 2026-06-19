import { listen } from "@tauri-apps/api/event";
import { computed, onMounted, onUnmounted, ref } from "vue";
import type {
  BrowserImportPreviewStackEntry,
  BrowserImportPreviewStackSnapshot,
} from "../../entities/browserImportPreview/model";
import {
  confirmBrowserImportPreview,
  dismissBrowserImportPreview,
  queryBrowserImportPreviewStack,
} from "../../shared/api/browserImportPreviewClient";

const BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT = "browser-import-preview-stack-changed";

export function useBrowserImportPreviewFlow() {
  const previewEntries = ref<BrowserImportPreviewStackEntry[]>([]);
  const actionLoadingPreviewId = ref<number | null>(null);
  const actionLoadingKind = ref<"cancel" | "confirm" | null>(null);
  let stopPreviewListener: (() => void) | null = null;

  const topPreview = computed<BrowserImportPreviewStackEntry | null>(() => {
    if (previewEntries.value.length === 0) {
      return null;
    }
    return previewEntries.value[previewEntries.value.length - 1] ?? null;
  });

  function applyPreviewSnapshot(snapshot: BrowserImportPreviewStackSnapshot): void {
    previewEntries.value = snapshot.entries;
    if (
      actionLoadingPreviewId.value !== null &&
      !snapshot.entries.some((entry) => entry.previewId === actionLoadingPreviewId.value)
    ) {
      actionLoadingPreviewId.value = null;
      actionLoadingKind.value = null;
    }
  }

  async function refreshPreviewStack(): Promise<void> {
    const snapshot = await queryBrowserImportPreviewStack();
    applyPreviewSnapshot(snapshot);
  }

  async function dismissTopPreview(): Promise<void> {
    const preview = topPreview.value;
    if (preview === null || actionLoadingPreviewId.value !== null) {
      return;
    }

    actionLoadingPreviewId.value = preview.previewId;
    actionLoadingKind.value = "cancel";
    try {
      // Event payloads are the authoritative stack stream. Applying the command
      // response here can overwrite a newer event from the next prepare step.
      await dismissBrowserImportPreview(preview.previewId);
    } finally {
      actionLoadingPreviewId.value = null;
      actionLoadingKind.value = null;
    }
  }

  async function confirmTopPreview(): Promise<void> {
    const preview = topPreview.value;
    if (preview === null || actionLoadingPreviewId.value !== null) {
      return;
    }

    actionLoadingPreviewId.value = preview.previewId;
    actionLoadingKind.value = "confirm";
    try {
      // The backend emits the authoritative snapshot before starting the next
      // prepare task, so the command return should not overwrite newer events.
      await confirmBrowserImportPreview(preview.previewId);
    } finally {
      actionLoadingPreviewId.value = null;
      actionLoadingKind.value = null;
    }
  }

  onMounted(() => {
    void (async () => {
      stopPreviewListener = await listen<BrowserImportPreviewStackSnapshot>(
        BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT,
        (event) => {
          applyPreviewSnapshot(event.payload);
        },
      );
      await refreshPreviewStack();
    })();
  });

  onUnmounted(() => {
    stopPreviewListener?.();
    stopPreviewListener = null;
  });

  return {
    actionLoadingPreviewId,
    actionLoadingKind,
    confirmTopPreview,
    dismissTopPreview,
    previewEntries,
    refreshPreviewStack,
    topPreview,
  };
}
