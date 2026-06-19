export interface BrowserImportPreviewStackEntry {
  previewId: number;
  sourceUri: string;
  entryUrl: string;
  displayName: string;
  serverAddr: string;
  claimCode: string;
  consumeUrl: string;
  receivedAtMs: number;
}

export interface BrowserImportPreviewStackSnapshot {
  entries: BrowserImportPreviewStackEntry[];
}
