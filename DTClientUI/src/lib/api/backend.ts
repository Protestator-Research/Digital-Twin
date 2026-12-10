import type {
  AppEvent,
  ConnectionStatus,
  ExportKind,
  ProjectInfo,
  SamplePage,
  Settings,
  SettingsView,
  TwinSnapshot,
} from "./types";

/** All rejections of these promises are `BackendError` objects. */
export interface Backend {
  getSettings(): Promise<SettingsView>;
  /** Passwords: null = keep the stored one, "" = remove it. */
  saveSettings(
    settings: Settings,
    restPassword: string | null,
    mqttPassword: string | null,
  ): Promise<SettingsView>;
  /** Logs in at the SysML v2 server; on success starts the MQTT connection (its state arrives as events). Rejects with a BackendError if the settings are invalid or the REST login fails. */
  connect(): Promise<void>;
  disconnect(): Promise<void>;
  getStatus(): Promise<ConnectionStatus>;
  listProjects(): Promise<ProjectInfo[]>;
  openTwin(projectId: string, twinId: string): Promise<TwinSnapshot>;
  closeTwin(twinId: string): Promise<void>;
  getTwin(twinId: string): Promise<TwinSnapshot>;
  /** The first `limit` samples of the node with seq > afterSeq, oldest first. */
  getSamples(twinId: string, path: string, afterSeq: number, limit: number): Promise<SamplePage>;
  /** Registers a handler for the events of the core; resolves with a function that removes it. */
  subscribe(handler: (event: AppEvent) => void): Promise<() => void>;
  /** Opens a file dialog for the CA file; null if cancelled. */
  pickCaFile(): Promise<string | null>;
  /** Opens a save dialog (suggesting `suggestedName`) and writes `contents` to the chosen file; resolves with the path, or null if the user cancelled. */
  saveExport(suggestedName: string, kind: ExportKind, contents: Uint8Array): Promise<string | null>;
}
