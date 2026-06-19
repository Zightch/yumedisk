export interface BrowserImportPreviewStackEntry {
  previewId: number;
  displayName: string;
  serverAddr: string;
  claimCode: string;
  receivedAtMs: number;
}

export interface BrowserImportPreviewStackSnapshot {
  entries: BrowserImportPreviewStackEntry[];
}
