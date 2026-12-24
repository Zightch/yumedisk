import { invoke } from "@tauri-apps/api/core";
import type { AppSessionSnapshot } from "../../entities/appSession/model";

export async function restoreClientState(): Promise<void> {
  return invoke<void>("restore_client_state");
}

export async function openAppSession(): Promise<AppSessionSnapshot> {
  return invoke<AppSessionSnapshot>("open_app_session");
}

export async function notifyMainWindowReady(): Promise<void> {
  return invoke<void>("notify_main_window_ready");
}

export async function notifyAppSessionReady(): Promise<void> {
  return invoke<void>("notify_app_session_ready");
}
