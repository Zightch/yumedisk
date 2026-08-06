import { invoke } from "@tauri-apps/api/core";
import type { DiagnosticStatus } from "../../entities/diagnostics/model";

export async function queryDiagnosticStatus(): Promise<DiagnosticStatus> {
  return invoke<DiagnosticStatus>("query_diagnostic_status");
}

export async function startDiagnostics(): Promise<DiagnosticStatus> {
  return invoke<DiagnosticStatus>("start_diagnostics");
}

export async function stopDiagnostics(): Promise<DiagnosticStatus> {
  return invoke<DiagnosticStatus>("stop_diagnostics");
}
