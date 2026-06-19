import { invoke } from "@tauri-apps/api/core";
import type { BrowserImportPreviewStackSnapshot } from "../../entities/browserImportPreview/model";

export async function queryBrowserImportPreviewStack(): Promise<BrowserImportPreviewStackSnapshot> {
  return invoke<BrowserImportPreviewStackSnapshot>("query_browser_import_preview_stack");
}

export async function dismissBrowserImportPreview(
  previewId: number,
): Promise<BrowserImportPreviewStackSnapshot> {
  return invoke<BrowserImportPreviewStackSnapshot>("dismiss_browser_import_preview", {
    request: { previewId },
  });
}

export async function confirmBrowserImportPreview(
  previewId: number,
): Promise<BrowserImportPreviewStackSnapshot> {
  return invoke<BrowserImportPreviewStackSnapshot>("confirm_browser_import_preview", {
    request: { previewId },
  });
}
