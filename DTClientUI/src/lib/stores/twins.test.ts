import { beforeEach, describe, expect, it, vi } from "vitest";
import type { Backend } from "../api/backend";
import type { NodeInfo, TwinInfo, TwinSnapshot, TwinUpdate } from "../api/types";
import { deferred, stubBackend } from "./testing";

const holder = vi.hoisted(() => ({ backend: null as unknown as Backend }));
vi.mock("../api", () => ({ getBackend: () => holder.backend }));

import { notices } from "./notices.svelte";
import { TwinsStore } from "./twins.svelte";

const twin: TwinInfo = { id: "t1", projectId: "p1", name: "T", commitId: "c", problem: null };

const node = (path: string, count = 0): NodeInfo => ({
  path,
  name: path.split("/").at(-1)!,
  parent: path.includes("/") ? path.split("/").slice(0, -1).join("/") : null,
  kind: "variable",
  valueType: "real",
  latest: null,
  sampleCount: count,
  warning: null,
});

const snapshot = (revision: number, nodes: NodeInfo[] = []): TwinSnapshot => ({
  twinId: "t1",
  projectId: "p1",
  name: "T",
  state: "loading",
  message: null,
  nodes,
  invalidMessages: 0,
  lastInvalid: null,
  revision,
});

const update = (revision: number, nodes: NodeInfo[] = [], state: TwinUpdate["state"] = "live"): TwinUpdate => ({
  twinId: "t1",
  revision,
  state,
  message: null,
  nodes,
  invalidMessages: 0,
  lastInvalid: null,
});

let store: TwinsStore;
beforeEach(() => {
  notices.clear();
  store = new TwinsStore();
});

describe("TwinsStore", () => {
  it("applies updates that arrive while openTwin is pending, in order, after the snapshot", async () => {
    const d = deferred<TwinSnapshot>();
    holder.backend = stubBackend({ openTwin: () => d.promise });
    const opening = store.open(twin);
    await Promise.resolve();
    expect(store.opening.has("t1")).toBe(true);
    store.handleUpdate(update(4, [node("old", 1)])); // older than the snapshot: contained in it
    store.handleUpdate(update(6, [node("a", 2)]));
    store.handleUpdate(update(7, [node("b", 1)], "no_data"));
    d.resolve(snapshot(5, [node("old", 1)]));
    await opening;
    const s = store.active!;
    expect(s.revision).toBe(7);
    expect([...s.nodes.keys()].sort()).toEqual(["a", "b", "old"]);
    expect(s.state).toBe("no_data");
    expect(store.opening.size).toBe(0);
    expect(store.activeId).toBe("t1");
  });

  it("applies an update only if its revision is higher", async () => {
    holder.backend = stubBackend({ openTwin: async () => snapshot(10, [node("a", 5)]) });
    await store.open(twin);
    const s = store.active!;
    store.handleUpdate(update(10, [node("a", 6)]));
    store.handleUpdate(update(9, [node("z", 1)]));
    expect(s.nodes.get("a")?.sampleCount).toBe(5);
    expect(s.nodes.has("z")).toBe(false);
    store.handleUpdate(update(11, [node("a", 6)]));
    expect(s.nodes.get("a")?.sampleCount).toBe(6);
    expect(s.revision).toBe(11);
    // a lower sampleCount never replaces a node, even in a newer update
    store.handleUpdate(update(12, [node("a", 3)]));
    expect(s.nodes.get("a")?.sampleCount).toBe(6);
  });

  it("takes a full resync update only if its revision is greater than the merged state", async () => {
    holder.backend = stubBackend({ openTwin: async () => snapshot(10, [node("a", 5)]) });
    await store.open(twin);
    const s = store.active!;
    store.handleUpdate(update(11, [node("b", 2)]));
    const resync = (revision: number): TwinUpdate => ({
      ...update(revision, [node("a", 7), node("b", 3), node("c", 1)], "no_data"),
      message: "resynced",
      invalidMessages: 4,
    });
    store.handleUpdate(resync(11)); // equal: already contained
    expect(s.state).toBe("live");
    expect(s.nodes.has("c")).toBe(false);
    expect(s.invalidMessages).toBe(0);
    store.handleUpdate(resync(12));
    expect(s.revision).toBe(12);
    expect(s.state).toBe("no_data");
    expect(s.message).toBe("resynced");
    expect(s.invalidMessages).toBe(4);
    expect([...s.nodes.keys()].sort()).toEqual(["a", "b", "c"]);
    expect(s.nodes.get("a")?.sampleCount).toBe(7);
    expect(s.nodes.get("b")?.sampleCount).toBe(3);
  });

  it("drops events for an unknown twin while another twin is opening", async () => {
    const d = deferred<TwinSnapshot>();
    holder.backend = stubBackend({ openTwin: (_p, id) => (id === "t1" ? d.promise : Promise.resolve({ ...snapshot(0), twinId: id })) });
    const opening = store.open(twin);
    await Promise.resolve();
    store.handleUpdate({ ...update(5, [node("x", 1)]), twinId: "ghost" });
    store.handleUpdate(update(1, [node("a", 1)]));
    d.resolve(snapshot(0));
    await opening;
    expect(store.sessions.map((s) => s.twinId)).toEqual(["t1"]);
    expect([...store.active!.nodes.keys()]).toEqual(["a"]);
    // the ghost update was not kept for a later open of that twin
    await store.open({ ...twin, id: "ghost" });
    expect(store.sessions.find((s) => s.twinId === "ghost")!.nodes.size).toBe(0);
  });

  it("rebuilds the child index only for new nodes", async () => {
    holder.backend = stubBackend({ openTwin: async () => snapshot(1, [node("a", 1)]) });
    await store.open(twin);
    const s = store.active!;
    const index = s.index;
    store.handleUpdate(update(2, [node("a", 2)]));
    expect(s.index).toBe(index);
    store.handleUpdate(update(3, [node("b", 1)]));
    expect(s.index).not.toBe(index);
    expect(s.rows.map((r) => r.id)).toEqual(["a", "b"]);
  });

  it("does not send openTwin before a pending closeTwin has finished", async () => {
    const close = deferred<void>();
    const calls: string[] = [];
    holder.backend = stubBackend({
      openTwin: async () => {
        calls.push("open");
        return snapshot(0);
      },
      closeTwin: () => {
        calls.push("close");
        return close.promise;
      },
    });
    await store.open(twin);
    calls.length = 0;
    const closing = store.close("t1");
    expect(store.sessions).toHaveLength(0);
    const reopening = store.open(twin);
    await new Promise((r) => setTimeout(r, 10));
    expect(calls).toEqual(["close"]);
    expect(store.opening.has("t1")).toBe(true);
    close.resolve();
    await Promise.all([closing, reopening]);
    expect(calls).toEqual(["close", "open"]);
    expect(store.sessions).toHaveLength(1);
  });

  it("still opens after a failed closeTwin and reports the error", async () => {
    holder.backend = stubBackend({
      openTwin: async () => snapshot(0),
      closeTwin: () => Promise.reject({ kind: "server", message: "boom" }),
    });
    await store.open(twin);
    await store.close("t1");
    await store.open(twin);
    expect(store.sessions).toHaveLength(1);
    expect(notices.items.map((n) => n.kind)).toEqual(["server"]);
  });

  it("ignores events for a twin that is closed", async () => {
    holder.backend = stubBackend({ openTwin: async () => snapshot(0), closeTwin: async () => {} });
    await store.open(twin);
    await store.close("t1");
    store.handleUpdate(update(1, [node("a", 1)]));
    expect(store.sessions).toHaveLength(0);
    expect(store.activeId).toBeNull();
    // an old buffered update must not leak into the next open
    holder.backend = stubBackend({ openTwin: async () => snapshot(0) });
    await store.open(twin);
    expect(store.active!.nodes.size).toBe(0);
  });

  it("shows an open error and cleans up", async () => {
    holder.backend = stubBackend({ openTwin: () => Promise.reject({ kind: "network", message: "down" }) });
    await store.open(twin);
    expect(store.sessions).toHaveLength(0);
    expect(store.opening.size).toBe(0);
    expect(notices.items[0].kind).toBe("network");
  });

  it("does not open a twin with a problem and activates one that is open", async () => {
    const open = vi.fn(async () => snapshot(0));
    holder.backend = stubBackend({ openTwin: open });
    await store.open({ ...twin, problem: "no commit" });
    expect(open).not.toHaveBeenCalled();
    await store.open(twin);
    await store.open(twin);
    expect(open).toHaveBeenCalledTimes(1);
  });

  it("activates the neighbour after closing the active tab", async () => {
    holder.backend = stubBackend({
      openTwin: async (_p, id) => ({ ...snapshot(0), twinId: id }),
      closeTwin: async () => {},
    });
    for (const id of ["a", "b", "c"]) await store.open({ ...twin, id });
    store.activate("b");
    await store.close("b");
    expect(store.activeId).toBe("c");
    await store.close("c");
    expect(store.activeId).toBe("a");
  });
});
