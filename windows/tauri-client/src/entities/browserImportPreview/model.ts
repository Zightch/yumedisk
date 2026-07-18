export type BrowserImportPreviewPreparePhase = "preparing" | "ready" | "failed";

export interface BrowserImportPreviewStackEntry {
  previewId: number;
  displayName: string;
  serverUrl: string;
  claimCode: string;
  receivedAtMs: number;
  preparePhase: BrowserImportPreviewPreparePhase;
  capacityBytes: number | null;
  readOnly: boolean | null;
  errorText: string | null;
}

export interface BrowserImportPreviewStackSnapshot {
  entries: BrowserImportPreviewStackEntry[];
}
