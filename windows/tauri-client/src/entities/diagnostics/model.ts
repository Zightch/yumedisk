export type DiagnosticState =
  | "stopped"
  | "starting"
  | "running"
  | "stopping"
  | "failed";

export interface DiagnosticStatus {
  state: DiagnosticState;
  startedAtUnixMs: number | null;
  sessionDirectory: string | null;
  logRoot: string;
  failureMessage: string | null;
  canStart: boolean;
  canStop: boolean;
  busy: boolean;
  cleanupRequired: boolean;
}
