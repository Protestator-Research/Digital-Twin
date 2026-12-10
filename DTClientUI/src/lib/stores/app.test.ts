import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import type { Backend } from "../api/backend";
import type { AppEvent, ConnectionStatus, ProjectInfo, SettingsView } from "../api/types";
import { deferred, stubBackend } from "./testing";

const holder = vi.hoisted(() => ({ backend: null as unknown as Backend }));
vi.mock("../api", () => ({ getBackend: () => holder.backend }));

import { AppStore, SLOW_INIT_MS } from "./app.svelte";
import { notices } from "./notices.svelte";

const status = (rest: ConnectionStatus["rest"]["state"], mqtt: ConnectionStatus["mqtt"]["state"]): ConnectionStatus => ({
  rest: { state: rest, message: null },
  mqtt: { state: mqtt, message: null },
});

const projects: ProjectInfo[] = [{ id: "p", name: "P", description: null, twins: [], twinsError: null }];
const settingsView = { settings: {}, restPasswordSet: false, mqttPasswordSet: false, passwordStorage: "keychain", warnings: [] } as unknown as SettingsView;

let store: AppStore;
beforeEach(() => {
  notices.clear();
  store = new AppStore();
});

describe("AppStore.connect", () => {
  it("sets the busy flag while connecting and loads the projects", async () => {
    const d = deferred<void>();
    holder.backend = stubBackend({ connect: () => d.promise, listProjects: async () => projects });
    const p = store.connect();
    expect(store.connecting).toBe(true);
    expect(store.busy).toBe(true);
    d.resolve();
    await p;
    expect(store.busy).toBe(false);
    expect(store.projects).toEqual(projects);
    expect(store.projectsState).toBe("loaded");
  });

  it("shows a failed connect and does not load projects", async () => {
    const list = vi.fn(async () => projects);
    holder.backend = stubBackend({ connect: () => Promise.reject({ kind: "unauthorized", message: "no" }), listProjects: list });
    await store.connect();
    expect(store.busy).toBe(false);
    expect(list).not.toHaveBeenCalled();
    expect(notices.items.map((n) => n.kind)).toEqual(["unauthorized"]);
  });

  it("shows a failing project list", async () => {
    holder.backend = stubBackend({ connect: async () => {}, listProjects: () => Promise.reject({ kind: "throttled", message: "429" }) });
    await store.connect();
    expect(store.projectsState).toBe("error");
    expect(notices.items.map((n) => n.kind)).toEqual(["throttled"]);
  });

  it("lets the user disconnect during connect; the cancelled connect shows no error", async () => {
    const d = deferred<void>();
    const list = vi.fn(async () => projects);
    holder.backend = stubBackend({ connect: () => d.promise, disconnect: async () => d.reject({ kind: "not_connected", message: "cancelled" }), listProjects: list });
    const connecting = store.connect();
    const disconnecting = store.disconnect();
    expect(store.disconnecting).toBe(true);
    await Promise.all([connecting, disconnecting]);
    expect(notices.items).toEqual([]);
    expect(list).not.toHaveBeenCalled();
    expect(store.busy).toBe(false);
  });

  it("does not list projects when a connect that was cancelled still resolves", async () => {
    const d = deferred<void>();
    const list = vi.fn(async () => projects);
    holder.backend = stubBackend({ connect: () => d.promise, disconnect: async () => d.resolve(), listProjects: list });
    const connecting = store.connect();
    await store.disconnect();
    await connecting;
    expect(list).not.toHaveBeenCalled();
  });

  it("still shows not_connected when the user did not cancel", async () => {
    holder.backend = stubBackend({ connect: () => Promise.reject({ kind: "not_connected", message: "x" }) });
    await store.connect();
    expect(notices.items.map((n) => n.kind)).toEqual(["not_connected"]);
  });

  it("ignores a second connect while one runs", async () => {
    const d = deferred<void>();
    const connect = vi.fn(() => d.promise);
    holder.backend = stubBackend({ connect, listProjects: async () => [] });
    const a = store.connect();
    await store.connect();
    d.resolve();
    await a;
    expect(connect).toHaveBeenCalledTimes(1);
  });
});

describe("AppStore.init", () => {
  it("subscribes before asking for the status, and an older status reply does not overwrite a newer event", async () => {
    const order: string[] = [];
    const statusReply = deferred<ConnectionStatus>();
    let handler: (e: AppEvent) => void = () => {};
    holder.backend = stubBackend({
      subscribe: async (h) => {
        order.push("subscribe");
        handler = h;
        return () => {};
      },
      getStatus: () => {
        order.push("getStatus");
        return statusReply.promise;
      },
      getSettings: async () => settingsView,
    });
    const init = store.init();
    await vi.waitFor(() => expect(order).toEqual(["subscribe", "getStatus"]));
    handler({ type: "connection", status: status("connected", "connected") });
    statusReply.resolve(status("disconnected", "disconnected"));
    await init;
    expect(store.status.rest.state).toBe("connected");
    expect(store.settingsView).toBe(settingsView);
  });

  it("uses the status reply if no event came, and loads the projects if REST is already connected", async () => {
    holder.backend = stubBackend({
      subscribe: async () => () => {},
      getStatus: async () => status("connected", "connecting"),
      getSettings: async () => settingsView,
      listProjects: async () => projects,
    });
    await store.init();
    expect(store.status.mqtt.state).toBe("connecting");
    expect(store.projects).toEqual(projects);
    expect(store.projectsState).toBe("loaded");
  });

  it("does not load projects when REST is not connected", async () => {
    const list = vi.fn(async () => projects);
    holder.backend = stubBackend({
      subscribe: async () => () => {},
      getStatus: async () => status("disconnected", "disconnected"),
      getSettings: async () => settingsView,
      listProjects: list,
    });
    await store.init();
    expect(list).not.toHaveBeenCalled();
    expect(store.projectsState).toBe("idle");
  });

  it("unsubscribes at once if dispose came before subscribe resolved", async () => {
    const sub = deferred<() => void>();
    const off = vi.fn();
    holder.backend = stubBackend({ subscribe: () => sub.promise, getStatus: async () => status("disconnected", "disconnected"), getSettings: async () => settingsView });
    const init = store.init();
    store.dispose();
    sub.resolve(off);
    await init;
    expect(off).toHaveBeenCalledTimes(1);
    store.dispose();
    expect(off).toHaveBeenCalledTimes(1);
  });

  it("unsubscribes on dispose after init", async () => {
    const off = vi.fn();
    holder.backend = stubBackend({ subscribe: async () => off, getStatus: async () => status("disconnected", "disconnected"), getSettings: async () => settingsView });
    await store.init();
    store.dispose();
    expect(off).toHaveBeenCalledTimes(1);
  });

  it("shows a failing subscription and keeps going", async () => {
    holder.backend = stubBackend({
      subscribe: () => Promise.reject({ kind: "internal", message: "no channel" }),
      getStatus: async () => status("disconnected", "disconnected"),
      getSettings: async () => settingsView,
    });
    await store.init();
    expect(notices.items.map((n) => n.kind)).toEqual(["internal"]);
    expect(store.settingsView).toBe(settingsView);
  });
});

describe("AppStore.init slow start", () => {
  afterEach(() => vi.useRealTimers());

  it("shows a calm hint after three seconds and removes it when init is done", async () => {
    vi.useFakeTimers();
    const settings = deferred<SettingsView>();
    holder.backend = stubBackend({
      subscribe: async () => () => {},
      getStatus: async () => status("disconnected", "disconnected"),
      getSettings: () => settings.promise,
    });
    const init = store.init();
    await vi.advanceTimersByTimeAsync(SLOW_INIT_MS - 100);
    expect(notices.items).toEqual([]);
    await vi.advanceTimersByTimeAsync(200);
    expect(notices.items).toHaveLength(1);
    expect(notices.items[0]).toMatchObject({ level: "info" });
    expect(notices.items[0].title).toMatch(/password storage/);
    settings.resolve(settingsView);
    await init;
    expect(notices.items).toEqual([]);
  });

  it("shows no hint for a fast start, and the error when the core could not start", async () => {
    vi.useFakeTimers();
    holder.backend = stubBackend({
      subscribe: () => Promise.reject({ kind: "internal", message: "core did not start" }),
      getStatus: async () => status("disconnected", "disconnected"),
      getSettings: () => Promise.reject({ kind: "internal", message: "core did not start" }),
    });
    await store.init();
    await vi.advanceTimersByTimeAsync(SLOW_INIT_MS * 2);
    expect(notices.items.every((n) => n.level === "error")).toBe(true);
    expect(notices.items.map((n) => n.detail)).toEqual(["core did not start"]);
  });

  it("removes the hint when init fails after it was shown", async () => {
    vi.useFakeTimers();
    const settings = deferred<SettingsView>();
    holder.backend = stubBackend({
      subscribe: async () => () => {},
      getStatus: async () => status("disconnected", "disconnected"),
      getSettings: () => settings.promise,
    });
    const init = store.init();
    await vi.advanceTimersByTimeAsync(SLOW_INIT_MS + 100);
    settings.reject({ kind: "internal", message: "could not start" });
    await init;
    expect(notices.items.map((n) => n.level)).toEqual(["error"]);
  });
});

describe("AppStore settings", () => {
  it("rejects with BackendErrors so the dialog can show them", async () => {
    holder.backend = stubBackend({
      getSettings: () => Promise.reject("plain"),
      saveSettings: () => Promise.reject({ kind: "config", message: "bad port" }),
      pickCaFile: () => Promise.reject(new Error("no dialog")),
    });
    await expect(store.loadSettings()).rejects.toEqual({ kind: "internal", message: "plain" });
    await expect(store.saveSettings({} as never, null, null)).rejects.toEqual({ kind: "config", message: "bad port" });
    await expect(store.pickCaFile()).rejects.toEqual({ kind: "internal", message: "no dialog" });
    expect(notices.items).toEqual([]);
  });

  it("keeps the saved view", async () => {
    holder.backend = stubBackend({ saveSettings: async () => settingsView });
    await store.saveSettings({} as never, null, null);
    expect(store.settingsView).toBe(settingsView);
  });
});
