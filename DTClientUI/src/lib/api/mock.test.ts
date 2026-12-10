import { beforeEach, describe, expect, it } from "vitest";
import { MockBackend } from "./mock";
import type { AppEvent, NodeInfo, TwinUpdate } from "./types";
import { nodesToMap, mergeNodes } from "../util/tree";

let t = 1_700_000_000_000;
let backend: MockBackend;
let events: AppEvent[];

async function setup(sampleCap?: number) {
  t = 1_700_000_000_000;
  backend = new MockBackend({ latencyMs: 0, autoTick: false, now: () => t, sampleCap });
  events = [];
  await backend.subscribe((e) => events.push(e));
}

const twinUpdates = (id: string): TwinUpdate[] =>
  events.flatMap((e) => (e.type === "twin" && e.update.twinId === id ? [e.update] : []));

async function connected() {
  await backend.connect();
}

beforeEach(() => setup());

describe("connection", () => {
  it("starts disconnected", async () => {
    expect(await backend.getStatus()).toEqual({
      rest: { state: "disconnected", message: null },
      mqtt: { state: "disconnected", message: null },
    });
  });

  it("goes through connecting to connected and emits connection events", async () => {
    await connected();
    const states = events.flatMap((e) => (e.type === "connection" ? [`${e.status.rest.state}/${e.status.mqtt.state}`] : []));
    expect(states).toEqual(["connecting/disconnected", "connected/connecting", "connected/connected"]);
    expect((await backend.getStatus()).mqtt.state).toBe("connected");
  });

  it("rejects the user 'fail' with unauthorized", async () => {
    const view = await backend.getSettings();
    await backend.saveSettings({ ...view.settings, restUser: "fail" }, null, null);
    await expect(backend.connect()).rejects.toMatchObject({ kind: "unauthorized" });
    const status = await backend.getStatus();
    expect(status.rest.state).toBe("refused");
    expect(status.rest.message).toBeTruthy();
  });

  it("shows a refused MQTT login and a TLS error", async () => {
    const view = await backend.getSettings();
    await backend.saveSettings({ ...view.settings, mqttUseRestLogin: false, mqttUser: "refused" }, null, null);
    await backend.connect();
    expect((await backend.getStatus()).mqtt.state).toBe("refused");
    await backend.disconnect();
    await backend.saveSettings({ ...view.settings, mqttCaFile: "/tmp/bad.pem" }, null, null);
    await backend.connect();
    expect((await backend.getStatus()).mqtt.state).toBe("tls_error");
  });

  it("disconnects both links", async () => {
    await connected();
    await backend.disconnect();
    const s = await backend.getStatus();
    expect([s.rest.state, s.mqtt.state]).toEqual(["disconnected", "disconnected"]);
  });

  it("stops events after unsubscribe", async () => {
    const seen: AppEvent[] = [];
    const off = await backend.subscribe((e) => seen.push(e));
    off();
    await connected();
    expect(seen).toEqual([]);
  });
});

describe("settings", () => {
  it("keeps, replaces and removes passwords", async () => {
    expect((await backend.getSettings()).restPasswordSet).toBe(true);
    const { settings } = await backend.getSettings();
    expect((await backend.saveSettings(settings, null, null)).restPasswordSet).toBe(true);
    expect((await backend.saveSettings(settings, "", "secret")).restPasswordSet).toBe(false);
    const v = await backend.saveSettings(settings, null, null);
    expect(v.mqttPasswordSet).toBe(true);
  });

  it("rejects invalid values with kind config", async () => {
    const { settings } = await backend.getSettings();
    await expect(backend.saveSettings({ ...settings, mqttPort: 0 }, null, null)).rejects.toMatchObject({ kind: "config" });
    await expect(backend.saveSettings({ ...settings, restBaseUrl: "nope" }, null, null)).rejects.toMatchObject({ kind: "config" });
  });

  it("reports warnings and the password storage", async () => {
    const { settings } = await backend.getSettings();
    const v = await backend.saveSettings({ ...settings, mqttUseTls: false, restUser: "memory" }, null, null);
    expect(v.passwordStorage).toBe("memory_only");
    expect(v.warnings.length).toBeGreaterThan(0);
  });

  it("returns a path from the file dialog", async () => {
    expect(await backend.pickCaFile()).toMatch(/\.pem$/);
  });

  it("remembers an export and returns a path with the right extension", async () => {
    const bytes = new Uint8Array([1, 2, 3]);
    expect(await backend.saveExport("../sub/plot", "png", bytes)).toMatch(/\/plot\.png$/);
    expect(backend.lastExport).toEqual({ name: "plot.png", kind: "png", contents: bytes });
    expect(await backend.saveExport("data.csv", "csv", bytes)).toMatch(/\/data\.csv$/);
    expect(backend.lastExport?.name).toBe("data.csv");
  });
});

describe("projects", () => {
  it("requires a connection", async () => {
    await expect(backend.listProjects()).rejects.toMatchObject({ kind: "not_connected" });
  });

  it("offers every UI state", async () => {
    await connected();
    const projects = await backend.listProjects();
    expect(projects.some((p) => p.twinsError !== null)).toBe(true);
    expect(projects.some((p) => p.twins.length === 0 && p.twinsError === null)).toBe(true);
    const twins = projects.flatMap((p) => p.twins);
    expect(twins.some((x) => x.problem !== null)).toBe(true);
    expect(twins.every((x) => twins.filter((y) => y.id === x.id).length === 1)).toBe(true);
  });

  it("throttles once for the user 'throttle'", async () => {
    const { settings } = await backend.getSettings();
    await backend.saveSettings({ ...settings, restUser: "throttle" }, null, null);
    await connected();
    await expect(backend.listProjects()).rejects.toMatchObject({ kind: "throttled" });
    await expect(backend.listProjects()).resolves.toBeDefined();
  });
});

describe("twins", () => {
  it("refuses a twin with a problem and an unknown twin", async () => {
    await connected();
    await expect(backend.openTwin("p-factory", "t-paint")).rejects.toMatchObject({ kind: "config" });
    await expect(backend.openTwin("p-factory", "nope")).rejects.toMatchObject({ kind: "not_found" });
    await expect(backend.getTwin("t-conveyor")).rejects.toMatchObject({ kind: "not_found" });
  });

  it("opens empty in state subscribing and grows its tree over the first seconds", async () => {
    await connected();
    const snap = await backend.openTwin("p-factory", "t-conveyor");
    expect(snap).toMatchObject({ twinId: "t-conveyor", name: "ConveyorLine", state: "subscribing", nodes: [] });

    t += 500;
    backend.tick(t);
    const early = (await backend.getTwin("t-conveyor")).nodes.length;
    t += 2500;
    backend.tick(t);
    const later = (await backend.getTwin("t-conveyor")).nodes.length;
    expect(early).toBeGreaterThan(0);
    expect(later).toBeGreaterThan(early);
    expect((await backend.getTwin("t-conveyor")).state).toBe("live");
  });

  it("emits batched twin events: parents before children, merging by path equals the snapshot", async () => {
    await connected();
    await backend.openTwin("p-factory", "t-conveyor");
    for (let i = 0; i < 100; i++) {
      t += 100;
      backend.tick(t);
    }
    const updates = twinUpdates("t-conveyor");
    expect(updates.length).toBeGreaterThan(5);
    // batched: at most about 10 per second -> 10 s of simulated time gives at most ~100 events
    expect(updates.length).toBeLessThanOrEqual(101);

    let map = new Map<string, NodeInfo>();
    for (const u of updates) {
      const seen = new Set(map.keys());
      for (const n of u.nodes) {
        if (n.parent !== null) expect(seen.has(n.parent) || u.nodes.some((x) => x.path === n.parent)).toBe(true);
        seen.add(n.path);
      }
      map = mergeNodes(map, u.nodes);
    }
    const snap = await backend.getTwin("t-conveyor");
    expect(map).toEqual(nodesToMap(snap.nodes));
    for (const u of updates) {
      expect(u).toEqual(expect.objectContaining({ twinId: "t-conveyor", state: expect.any(String), invalidMessages: expect.any(Number) }));
    }
  });

  it("contains groups, variables of every type, a function under a variable and a warning", async () => {
    await connected();
    await backend.openTwin("p-factory", "t-conveyor");
    t += 20_000;
    backend.tick(t);
    const { nodes, invalidMessages, lastInvalid } = await backend.getTwin("t-conveyor");
    const kinds = new Set(nodes.map((n) => n.kind));
    expect(kinds).toEqual(new Set(["group", "variable", "function"]));
    const types = new Set(nodes.flatMap((n) => (n.valueType ? [n.valueType] : [])));
    expect(types).toEqual(new Set(["real", "integer", "boolean", "rational", "complex", "string"]));
    const fn = nodes.find((n) => n.kind === "function")!;
    expect(nodes.find((n) => n.path === fn.parent)?.kind).toBe("variable");
    expect(fn.latest?.parameters?.length).toBeGreaterThan(1);
    expect(fn.latest?.value).toBeNull();
    expect(nodes.some((n) => n.warning !== null)).toBe(true);
    expect(nodes.filter((n) => n.kind === "group").every((g) => g.latest === null && g.sampleCount === 0)).toBe(true);
    expect(invalidMessages).toBeGreaterThan(0);
    expect(lastInvalid).toBeTruthy();
    // nesting deeper than one level
    expect(nodes.some((n) => n.path.split("/").length >= 3)).toBe(true);
  });

  it("has one fast variable at about 20 samples per second", async () => {
    await connected();
    await backend.openTwin("p-factory", "t-conveyor");
    t += 1100;
    backend.tick(t);
    const before = (await backend.getTwin("t-conveyor")).nodes.find((n) => n.name === "vibration")!.sampleCount;
    t += 10_000;
    backend.tick(t);
    const after = (await backend.getTwin("t-conveyor")).nodes.find((n) => n.name === "vibration")!.sampleCount;
    expect(after - before).toBeGreaterThanOrEqual(195);
    expect(after - before).toBeLessThanOrEqual(205);
  });

  it("ends the press station in no_data and the battery in failed", async () => {
    await connected();
    await backend.openTwin("p-factory", "t-press");
    await backend.openTwin("p-energy", "t-battery");
    t += 4000;
    backend.tick(t);
    const press = await backend.getTwin("t-press");
    expect(press).toMatchObject({ state: "no_data", nodes: [] });
    expect(press.message).toBeTruthy();
    const battery = await backend.getTwin("t-battery");
    expect(battery.state).toBe("failed");
    expect(twinUpdates("t-press").at(-1)?.state).toBe("no_data");
  });

  it("goes offline on disconnect, keeps its data and recovers on connect", async () => {
    await connected();
    await backend.openTwin("p-energy", "t-substation");
    t += 3000;
    backend.tick(t);
    const count = (await backend.getTwin("t-substation")).nodes.length;
    await backend.disconnect();
    expect(twinUpdates("t-substation").at(-1)?.state).toBe("offline");
    t += 5000;
    backend.tick(t);
    const off = await backend.getTwin("t-substation");
    expect(off.state).toBe("offline");
    expect(off.nodes.length).toBe(count);
    const voltage = off.nodes.find((n) => n.name === "voltage")!.sampleCount;
    t += 5000;
    backend.tick(t);
    expect((await backend.getTwin("t-substation")).nodes.find((n) => n.name === "voltage")!.sampleCount).toBe(voltage);

    await connected();
    t += 3000;
    backend.tick(t);
    const back = await backend.getTwin("t-substation");
    expect(back.state).toBe("live");
    expect(back.nodes.find((n) => n.name === "voltage")!.sampleCount).toBeGreaterThan(voltage);
  });

  it("forgets a closed twin", async () => {
    await connected();
    await backend.openTwin("p-energy", "t-substation");
    await backend.closeTwin("t-substation");
    await expect(backend.getTwin("t-substation")).rejects.toMatchObject({ kind: "not_found" });
  });
});

describe("getSamples", () => {
  const path = "Line/Counter/pieces"; // integer every 700 ms from 800 ms

  async function openAndRun(ms: number) {
    await connected();
    await backend.openTwin("p-factory", "t-conveyor");
    t += ms;
    backend.tick(t);
  }

  it("numbers samples from 1 without gaps and sets time and value", async () => {
    await openAndRun(30_000);
    const page = await backend.getSamples("t-conveyor", path, 0, 1000);
    expect(page.samples.length).toBeGreaterThan(30);
    expect(page.samples.map((s) => s.seq)).toEqual(page.samples.map((_, i) => i + 1));
    expect(page.oldestSeq).toBe(1);
    expect(page.newestSeq).toBe(page.samples.length);
    expect(page.samples[0].value).toMatchObject({ valueType: "integer", number: 0, text: "0" });
    for (let i = 1; i < page.samples.length; i++) expect(page.samples[i].timeMs).toBeGreaterThan(page.samples[i - 1].timeMs);
    const node = (await backend.getTwin("t-conveyor")).nodes.find((n) => n.path === path)!;
    expect(node.sampleCount).toBe(page.newestSeq);
    expect(node.latest?.seq).toBe(page.newestSeq);
  });

  it("pages with afterSeq and limit", async () => {
    await openAndRun(30_000);
    const all = await backend.getSamples("t-conveyor", path, 0, 100000);
    const p1 = await backend.getSamples("t-conveyor", path, 0, 10);
    const p2 = await backend.getSamples("t-conveyor", path, 10, 10);
    expect(p1.samples.map((s) => s.seq)).toEqual([1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
    expect(p2.samples.map((s) => s.seq)).toEqual([11, 12, 13, 14, 15, 16, 17, 18, 19, 20]);
    expect(p2.newestSeq).toBe(all.newestSeq);
    const tail = await backend.getSamples("t-conveyor", path, all.newestSeq - 1, 10);
    expect(tail.samples.map((s) => s.seq)).toEqual([all.newestSeq]);
    const none = await backend.getSamples("t-conveyor", path, all.newestSeq, 10);
    expect(none.samples).toEqual([]);
    expect(none.newestSeq).toBe(all.newestSeq);
  });

  it("returns an empty page with 0/0 for a node without samples and not_found for unknown nodes", async () => {
    await openAndRun(30_000);
    const group = await backend.getSamples("t-conveyor", "Line", 0, 10);
    expect(group).toEqual({ samples: [], oldestSeq: 0, newestSeq: 0 });
    await expect(backend.getSamples("t-conveyor", "Nope", 0, 10)).rejects.toMatchObject({ kind: "not_found" });
    await expect(backend.getSamples("other", path, 0, 10)).rejects.toMatchObject({ kind: "not_found" });
  });

  it("holds function calls with parameters", async () => {
    await openAndRun(30_000);
    const page = await backend.getSamples("t-conveyor", "Line/Motor/setpoint/applySetpoint", 0, 100);
    expect(page.samples.length).toBeGreaterThan(3);
    expect(page.samples[0].value).toBeNull();
    expect(page.samples[0].parameters?.map((p) => p.name)).toEqual(["target", "rampSeconds", "force"]);
  });

  it("works like a ring buffer: only the newest samples are kept, seq keeps counting", async () => {
    await setup(50);
    await openAndRun(60_000);
    const fast = "Line/Sensors/vibration";
    const page = await backend.getSamples("t-conveyor", fast, 0, 1000);
    expect(page.samples).toHaveLength(50);
    expect(page.oldestSeq).toBeGreaterThan(1);
    expect(page.newestSeq).toBe(page.oldestSeq + 49);
    expect(page.samples[0].seq).toBe(page.oldestSeq);
    // asking from before the retained range starts at the oldest retained sample
    const behind = await backend.getSamples("t-conveyor", fast, 3, 5);
    expect(behind.samples.map((s) => s.seq)).toEqual([0, 1, 2, 3, 4].map((i) => page.oldestSeq + i));
    const node = (await backend.getTwin("t-conveyor")).nodes.find((n) => n.path === fast)!;
    expect(node.sampleCount).toBe(page.newestSeq);
  });
});

describe("revisions", () => {
  it("numbers the updates of a twin by 1 and gives snapshots the revision of the last update", async () => {
    await connected();
    const first = await backend.openTwin("p-factory", "t-conveyor");
    expect(first.revision).toBe(0);
    for (let i = 0; i < 40; i++) {
      t += 100;
      backend.tick(t);
    }
    const updates = twinUpdates("t-conveyor");
    expect(updates.map((u) => u.revision)).toEqual(updates.map((_, i) => i + 1));
    const snap = await backend.getTwin("t-conveyor");
    expect(snap.revision).toBe(updates.length);
  });

  it("keeps the counter across offline and resume", async () => {
    await connected();
    await backend.openTwin("p-energy", "t-substation");
    t += 3000;
    backend.tick(t);
    await backend.disconnect();
    await connected();
    t += 3000;
    backend.tick(t);
    const revs = twinUpdates("t-substation").map((u) => u.revision);
    expect(revs).toEqual(revs.map((_, i) => i + 1));
  });
});

describe("races and odd data", () => {
  it("answers with the data of the time of the call, after the latency of the command", async () => {
    backend = new MockBackend({ latencyMs: 0, latencyByCommand: { getTwin: 40 }, autoTick: false, now: () => t });
    events = [];
    await backend.subscribe((e) => events.push(e));
    await backend.connect();
    await new Promise((r) => setTimeout(r, 5));
    await backend.openTwin("p-energy", "t-substation");
    const pending = backend.getTwin("t-substation");
    t += 3000;
    backend.tick(t);
    const snap = await pending;
    expect(snap.revision).toBeLessThan(twinUpdates("t-substation").at(-1)!.revision);
  });

  it("lets replies overtake each other with different latencies", async () => {
    backend = new MockBackend({ latencyMs: 0, latencyByCommand: { getStatus: 30 }, autoTick: false, now: () => t });
    const order: string[] = [];
    const slow = backend.getStatus().then(() => order.push("getStatus"));
    const fast = backend.getSettings().then(() => order.push("getSettings"));
    await Promise.all([slow, fast]);
    expect(order).toEqual(["getSettings", "getStatus"]);
  });

  it("rejects a cancelled connect with not_connected", async () => {
    backend = new MockBackend({ latencyMs: 20, autoTick: false, now: () => t });
    const connecting = backend.connect();
    const outcome = connecting.then(
      () => "resolved",
      (e) => e.kind,
    );
    await backend.disconnect();
    expect(await outcome).toBe("not_connected");
    expect((await backend.getStatus()).rest.state).toBe("disconnected");
  });

  it("has a variable whose timestamps go backwards once", async () => {
    await connected();
    await backend.openTwin("p-factory", "t-conveyor");
    t += 15_000;
    backend.tick(t);
    const page = await backend.getSamples("t-conveyor", "Line/Sensors/skewed", 0, 100);
    const backSteps = page.samples.filter((s, i) => i > 0 && s.timeMs < page.samples[i - 1].timeMs);
    expect(backSteps).toHaveLength(1);
    expect(page.samples.map((s) => s.seq)).toEqual(page.samples.map((_, i) => i + 1));
  });

  it("widens an Integer variable to Real", async () => {
    await connected();
    await backend.openTwin("p-factory", "t-conveyor");
    t += 2200;
    backend.tick(t);
    const path = "Line/Counter/average";
    const before = (await backend.getTwin("t-conveyor")).nodes.find((n) => n.path === path)!;
    expect(before.valueType).toBe("integer");
    t += 10_000;
    backend.tick(t);
    const after = (await backend.getTwin("t-conveyor")).nodes.find((n) => n.path === path)!;
    expect(after.valueType).toBe("real");
    const lastUpdate = twinUpdates("t-conveyor").at(-1)!;
    expect(lastUpdate.nodes.find((n) => n.path === path)?.valueType).toBe("real");
  });

  it("can build a large tree", async () => {
    backend = new MockBackend({ latencyMs: 0, autoTick: false, now: () => t, largeTree: 400 });
    await backend.connect();
    await backend.openTwin("p-factory", "t-conveyor");
    t += 5000;
    backend.tick(t);
    const { nodes } = await backend.getTwin("t-conveyor");
    expect(nodes.length).toBeGreaterThan(400);
    expect(nodes.some((n) => n.path.startsWith("Bulk/Area3/"))).toBe(true);
  });
});
