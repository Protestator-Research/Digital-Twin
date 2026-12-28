import { getBackend } from "../api";
import type { ConnectionStatus, ProjectInfo, Settings, SettingsView } from "../api/types";
import { toBackendError } from "../util/errors";
import { notices } from "./notices.svelte";
import { twins } from "./twins.svelte";

/** After this long without an answer to the first calls, a hint is shown. */
export const SLOW_INIT_MS = 3000;

export type ProjectsState = "idle" | "loading" | "loaded" | "error";

const DISCONNECTED: ConnectionStatus = {
  rest: { state: "disconnected", message: null },
  mqtt: { state: "disconnected", message: null },
};

export class AppStore {
  settingsView = $state.raw<SettingsView | null>(null);
  status = $state.raw<ConnectionStatus>(DISCONNECTED);
  projects = $state.raw<ProjectInfo[]>([]);
  projectsState = $state<ProjectsState>("idle");
  settingsOpen = $state(false);
  /** connect() is running. */
  connecting = $state(false);
  /** disconnect() is running. */
  disconnecting = $state(false);

  busy = $derived(this.connecting || this.disconnecting);
  /** REST is connected or connecting: Connect is not offered. */
  linked = $derived(this.status.rest.state === "connected" || this.status.rest.state === "connecting");

  private unsubscribe: (() => void) | null = null;
  private disposed = false;
  /** A connection event arrived; an older getStatus reply must not overwrite it. */
  private eventSeen = false;
  /** The user pressed Disconnect while connect() was running. */
  private cancelled = false;

  async init(): Promise<void> {
    this.disposed = false;
    // The first calls can wait for the password storage of the operating system (unlock prompt).
    let slowNotice: number | null = null;
    const hint = setTimeout(() => {
      slowNotice = notices.info(
        "Waiting for the system's password storage",
        "The system may ask you to unlock it. The app continues as soon as it answers.",
      );
    }, SLOW_INIT_MS);
    try {
      await this.start();
    } finally {
      clearTimeout(hint);
      if (slowNotice !== null) notices.dismiss(slowNotice);
    }
  }

  private async start(): Promise<void> {
    const backend = getBackend();
    // Subscribe first, so that no event between the subscription and the status is lost.
    try {
      const off = await backend.subscribe((event) => {
        if (event.type === "connection") {
          this.eventSeen = true;
          this.status = event.status;
        } else {
          twins.handleUpdate(event.update);
        }
      });
      if (this.disposed) {
        off();
        return;
      }
      this.unsubscribe = off;
    } catch (e) {
      notices.push(e);
    }
    await Promise.all([
      backend.getSettings().then(
        (v) => {
          this.settingsView = v;
        },
        (e) => notices.push(e),
      ),
      backend.getStatus().then(
        (s) => {
          if (!this.eventSeen) this.status = s;
        },
        (e) => notices.push(e),
      ),
    ]);
    // After a reload the core may still be connected: show its projects.
    if (!this.disposed && this.status.rest.state === "connected") await this.refreshProjects();
  }

  dispose(): void {
    this.disposed = true;
    this.unsubscribe?.();
    this.unsubscribe = null;
  }

  async connect(): Promise<void> {
    if (this.busy) return;
    this.connecting = true;
    this.cancelled = false;
    try {
      await getBackend().connect();
      if (!this.cancelled) await this.refreshProjects();
    } catch (e) {
      const err = toBackendError(e);
      // A connect that the user cancelled rejects with not_connected: not an error.
      if (!(this.cancelled && err.kind === "not_connected")) notices.push(err);
    } finally {
      this.connecting = false;
      this.cancelled = false;
    }
  }

  async disconnect(): Promise<void> {
    if (this.disconnecting) return;
    if (this.connecting) this.cancelled = true;
    this.disconnecting = true;
    try {
      await getBackend().disconnect();
    } catch (e) {
      notices.push(e);
    } finally {
      this.disconnecting = false;
    }
  }

  async refreshProjects(): Promise<void> {
    this.projectsState = "loading";
    try {
      this.projects = await getBackend().listProjects();
      this.projectsState = "loaded";
    } catch (e) {
      this.projectsState = "error";
      notices.push(e);
    }
  }

  /** Loads the settings and rejects with a BackendError; used by the dialog, which shows the error itself. */
  async loadSettings(): Promise<SettingsView> {
    try {
      this.settingsView = await getBackend().getSettings();
      return this.settingsView;
    } catch (e) {
      throw toBackendError(e);
    }
  }

  /** Rejects with a BackendError; the dialog shows it. */
  async saveSettings(settings: Settings, restPassword: string | null, mqttPassword: string | null): Promise<void> {
    try {
      this.settingsView = await getBackend().saveSettings(settings, restPassword, mqttPassword);
    } catch (e) {
      throw toBackendError(e);
    }
  }

  /** Rejects with a BackendError; the dialog shows it. */
  async pickCaFile(): Promise<string | null> {
    try {
      return await getBackend().pickCaFile();
    } catch (e) {
      throw toBackendError(e);
    }
  }
}

export const app = new AppStore();
