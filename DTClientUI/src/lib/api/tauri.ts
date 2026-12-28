import { Channel, invoke } from "@tauri-apps/api/core";
import { toBackendError } from "../util/errors";
import type { Backend } from "./backend";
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

/** Largest export the Rust side accepts (`MAX_EXPORT_BYTES` in commands.rs). */
const MAX_EXPORT_BYTES = 32 * 1024 * 1024;

/** Calls a Rust command; every rejection becomes a BackendError. */
async function call<T>(command: string, args?: Record<string, unknown>): Promise<T> {
  try {
    return await invoke<T>(command, args);
  } catch (e) {
    throw toBackendError(e);
  }
}

export function createTauriBackend(): Backend {
  return {
    getSettings: () => call<SettingsView>("get_settings"),
    saveSettings: (settings: Settings, restPassword: string | null, mqttPassword: string | null) =>
      call<SettingsView>("save_settings", { settings, restPassword, mqttPassword }),
    connect: () => call<void>("connect"),
    disconnect: () => call<void>("disconnect"),
    getStatus: () => call<ConnectionStatus>("get_status"),
    listProjects: () => call<ProjectInfo[]>("list_projects"),
    openTwin: (projectId: string, twinId: string) => call<TwinSnapshot>("open_twin", { projectId, twinId }),
    closeTwin: (twinId: string) => call<void>("close_twin", { twinId }),
    getTwin: (twinId: string) => call<TwinSnapshot>("get_twin", { twinId }),
    getSamples: (twinId: string, path: string, afterSeq: number, limit: number) =>
      call<SamplePage>("get_samples", { twinId, path, afterSeq, limit }),
    async subscribe(handler: (event: AppEvent) => void) {
      const channel = new Channel<AppEvent>();
      channel.onmessage = handler;
      const id = await call<number>("subscribe", { channel });
      return () => {
        void call<void>("unsubscribe", { id }).catch(() => {});
      };
    },
    pickCaFile: () => call<string | null>("pick_ca_file"),
    saveExport: (suggestedName: string, kind: ExportKind, contents: Uint8Array) => {
      // Same limit as `check_export_size` on the Rust side; fail before the bytes are copied into an array.
      if (contents.length > MAX_EXPORT_BYTES) {
        return Promise.reject(
          toBackendError({
            kind: "internal",
            message: `The export is too large (${Math.floor(contents.length / (1024 * 1024))} MiB, at most ${MAX_EXPORT_BYTES / (1024 * 1024)} MiB).`,
          }),
        );
      }
      return call<string | null>("save_export", { suggestedName, kind, contents: Array.from(contents) });
    },
  };
}
