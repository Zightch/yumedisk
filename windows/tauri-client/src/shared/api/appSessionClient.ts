import { invoke } from "@tauri-apps/api/core";
import type {
  AppSessionSnapshot,
  RestoreClientStateSnapshot,
} from "../../entities/appSession/model";

export async function restoreClientState(): Promise<RestoreClientStateSnapshot> {
  return invoke<RestoreClientStateSnapshot>("restore_client_state");
}

export async function openAppSession(): Promise<AppSessionSnapshot> {
  return invoke<AppSessionSnapshot>("open_app_session");
}

export async function persistNetworkServerTlsDecisions(
  decisions: Record<string, boolean>,
): Promise<void> {
  return invoke<void>("persist_network_server_tls_decisions", {
    request: {
      decisions,
    },
  });
}

export async function notifyMainWindowReady(): Promise<void> {
  return invoke<void>("notify_main_window_ready");
}

export async function notifyAppSessionReady(): Promise<void> {
  return invoke<void>("notify_app_session_ready");
}

export function getErrorDetail(error: unknown): string | null {
  if (error && typeof error === "object") {
    const detail = Reflect.get(error, "detail");
    if (typeof detail === "string" && detail.length > 0) {
      return detail;
    }
  }

  return null;
}

export function getErrorMessage(error: unknown): string {
  if (typeof error === "string") {
    return error;
  }

  if (error && typeof error === "object") {
    const message = Reflect.get(error, "message");
    if (typeof message === "string" && message.length > 0) {
      return message;
    }

    const detail = Reflect.get(error, "detail");
    if (typeof detail === "string" && detail.length > 0) {
      return detail;
    }

    const code = Reflect.get(error, "code");
    if (typeof code === "string" && code.length > 0) {
      return code;
    }
  }

  return "未知错误";
}
