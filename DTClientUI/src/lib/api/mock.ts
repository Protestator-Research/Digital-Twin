import { SAMPLE_CAP } from "../util/samples";
import type { Backend } from "./backend";
import type {
  AppEvent,
  BackendError,
  BackendErrorKind,
  ConnectionStatus,
  ExportKind,
  LinkState,
  LinkStatus,
  NodeInfo,
  ParameterDto,
  ProjectInfo,
  SampleDto,
  SamplePage,
  Settings,
  SettingsView,
  TwinInfo,
  TwinSnapshot,
  TwinState,
  TwinUpdate,
  ValueDto,
  ValueType,
} from "./types";

/*
 * In-memory Backend for running the UI in a plain browser.
 *
 * Things to try (settings):
 *  - REST user "fail"      connect() rejects with unauthorized
 *  - REST user "down"      connect() rejects with network
 *  - REST user "throttle"  the first listProjects() rejects with throttled
 *  - REST user "memory"    passwords are "memory only"
 *  - MQTT login "refused" (REST login for MQTT off) -> MQTT state refused
 *  - CA file containing "bad" (TLS on)               -> MQTT state tls_error
 * Twins: ConveyorLine (rich, live), PressStation (ends in no data), PaintShop (cannot be opened),
 * BatteryStorage (fails), Substation (small). The project "Legacy Models" has a twinsError.
 */

export type CommandName =
  | "getSettings"
  | "saveSettings"
  | "connect"
  | "disconnect"
  | "getStatus"
  | "listProjects"
  | "openTwin"
  | "closeTwin"
  | "getTwin"
  | "getSamples"
  | "pickCaFile"
  | "saveExport";

export interface MockOptions {
  /** Simulated latency of calls in ms; 0 makes everything synchronous-ish and deterministic. */
  latencyMs?: number;
  /**
   * Latency per command (for example `{ getTwin: 400 }`), overrides `latencyMs`. Different latencies make
   * replies arrive out of order, as with concurrent Tauri commands. Data is read when the call is made
   * and delivered after the delay, like in the real core.
   */
  latencyByCommand?: Partial<Record<CommandName, number>>;
  /** Adds this many extra Real variables (nested in Bulk/AreaN/UnitM) to ConveyorLine. */
  largeTree?: number;
  /** Clock in ms, replaceable in tests. */
  now?: () => number;
  /** Run the simulation on a timer. Tests turn this off and call `tick`. */
  autoTick?: boolean;
  /** Ring buffer size per node. */
  sampleCap?: number;
  /** Interval of the simulation timer. */
  tickMs?: number;
}

const FLUSH_MS = 100;

function err(kind: BackendErrorKind, message: string): BackendError {
  return { kind, message };
}

// ---- value helpers ----------------------------------------------------------------------------

const real = (n: number): ValueDto => ({ valueType: "real", text: n.toFixed(3), number: n });
const integer = (n: number): ValueDto => ({ valueType: "integer", text: String(Math.trunc(n)), number: Math.trunc(n) });
const boolean = (b: boolean): ValueDto => ({ valueType: "boolean", text: b ? "true" : "false", number: b ? 1 : 0 });
const rational = (n: number, d: number): ValueDto => ({ valueType: "rational", text: `${n}/${d}`, number: n / d });
const complex = (re: number, im: number): ValueDto => ({
  valueType: "complex",
  text: `${re.toFixed(2)}${im < 0 ? "-" : "+"}${Math.abs(im).toFixed(2)}i`,
  number: null,
});
const text = (s: string): ValueDto => ({ valueType: "string", text: s, number: null });

function rng(seedText: string): () => number {
  let h = 1779033703 ^ seedText.length;
  for (let i = 0; i < seedText.length; i++) {
    h = Math.imul(h ^ seedText.charCodeAt(i), 3432918353);
    h = (h << 13) | (h >>> 19);
  }
  let a = h >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = a;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

// ---- scenarios --------------------------------------------------------------------------------

interface VarSpec {
  path: string;
  type: ValueType;
  startMs: number;
  intervalMs: number;
  gen: (i: number, tMs: number, rnd: () => number) => ValueDto;
  /** Sets a warning on the node after this many ms. */
  warnAtMs?: number;
  warning?: string;
  /** Timestamp of sample i, default: the due time. Lets the publisher's clock jump. */
  timeAt?: (i: number, dueMs: number) => number;
}

interface FnSpec {
  path: string;
  startMs: number;
  intervalMs: number;
  gen: (i: number, rnd: () => number) => ParameterDto[];
}

interface Scenario {
  vars: VarSpec[];
  fns: FnSpec[];
  timeline: { atMs: number; state: TwinState; message: string | null }[];
  invalid: { atMs: number; text: string }[];
}

const LIVE_TIMELINE: Scenario["timeline"] = [
  { atMs: 0, state: "subscribing", message: null },
  { atMs: 300, state: "loading", message: "Receiving the initial values." },
  { atMs: 2200, state: "live", message: null },
];

const RICH: Scenario = {
  vars: [
    { path: "Line/Motor/speed", type: "real", startMs: 300, intervalMs: 250, gen: (_i, t, r) => real(1200 + 300 * Math.sin(t / 4000) + r() * 20) },
    { path: "Line/Motor/running", type: "boolean", startMs: 400, intervalMs: 2500, gen: (i) => boolean(i % 4 !== 3) },
    { path: "Line/Motor/temperature", type: "real", startMs: 500, intervalMs: 1000, gen: (_i, t, r) => real(60 + 8 * Math.sin(t / 20000) + r()) },
    { path: "Line/Motor/setpoint", type: "integer", startMs: 600, intervalMs: 3000, gen: (i) => integer(1000 + 50 * (i % 5)) },
    { path: "Line/Counter/pieces", type: "integer", startMs: 800, intervalMs: 700, gen: (i) => integer(i) },
    { path: "Line/Counter/batchLabel", type: "string", startMs: 900, intervalMs: 5000, gen: (i) => text(`B-${1000 + i}`) },
    { path: "Line/Counter/yield", type: "rational", startMs: 1000, intervalMs: 2000, gen: (i) => rational(60 + (i % 30), 100) },
    { path: "Line/Sensors/vibration", type: "real", startMs: 1100, intervalMs: 50, gen: (_i, t, r) => real(0.5 * Math.sin(t / 90) + 0.2 * (r() - 0.5)) },
    { path: "Line/Sensors/impedance", type: "complex", startMs: 1200, intervalMs: 1500, gen: (i, _t, r) => complex(3.2 + 0.1 * Math.sin(i), 1.4 + r() * 0.1) },
    {
      path: "Line/Sensors/status",
      type: "string",
      startMs: 1300,
      intervalMs: 4000,
      gen: (i) => text(i < 2 ? "ok" : "42"),
      warnAtMs: 8000,
      warning: "A number arrived for a String variable; the sample was accepted.",
    },
    {
      // the publisher's clock jumps back by 4 s once (sample 5)
      path: "Line/Sensors/skewed",
      type: "real",
      startMs: 1400,
      intervalMs: 1000,
      gen: (_i, _t, r) => real(10 + r()),
      timeAt: (i, due) => (i === 5 ? due - 4000 : due),
    },
    {
      // Integer for the first samples, then it widens to Real
      path: "Line/Counter/average",
      type: "integer",
      startMs: 1500,
      intervalMs: 1000,
      gen: (i) => (i < 4 ? integer(10 + i) : real(10.5 + i * 0.25)),
    },
    { path: "Plant/Environment/ambient", type: "real", startMs: 1800, intervalMs: 3000, gen: (_i, t, r) => real(21 + 2 * Math.sin(t / 60000) + r() * 0.3) },
    { path: "Plant/Environment/humidity", type: "real", startMs: 2000, intervalMs: 3000, gen: (_i, _t, r) => real(40 + r() * 5) },
  ],
  fns: [
    {
      path: "Line/Motor/setpoint/applySetpoint",
      startMs: 700,
      intervalMs: 4000,
      gen: (i, r) => [
        { name: "target", value: integer(1000 + 50 * (i % 5)) },
        { name: "rampSeconds", value: real(1 + r() * 4) },
        { name: "force", value: boolean(i % 3 === 0) },
      ],
    },
  ],
  timeline: LIVE_TIMELINE,
  invalid: [
    { atMs: 7000, text: "Line/Motor/speed: payload is not valid JSON" },
    { atMs: 15000, text: 'Line/Counter/pieces: missing field "time_point"' },
  ],
};

const SMALL: Scenario = {
  vars: [
    { path: "Grid/voltage", type: "real", startMs: 400, intervalMs: 1000, gen: (_i, t, r) => real(230 + 3 * Math.sin(t / 5000) + r()) },
    { path: "Grid/breakerClosed", type: "boolean", startMs: 500, intervalMs: 5000, gen: (i) => boolean(i % 6 !== 5) },
    { path: "Grid/load", type: "integer", startMs: 600, intervalMs: 2000, gen: (i) => integer(40 + ((i * 7) % 25)) },
  ],
  fns: [],
  timeline: LIVE_TIMELINE,
  invalid: [],
};

const NO_DATA: Scenario = {
  vars: [],
  fns: [],
  timeline: [
    { atMs: 0, state: "subscribing", message: null },
    { atMs: 300, state: "loading", message: "Receiving the initial values." },
    { atMs: 3000, state: "no_data", message: "No message arrived within 3 seconds after the twin was announced." },
  ],
  invalid: [],
};

const FAILING: Scenario = {
  vars: [],
  fns: [],
  timeline: [
    { atMs: 0, state: "subscribing", message: null },
    { atMs: 600, state: "failed", message: "The server could not load the model: the commit has no elements." },
  ],
  invalid: [],
};

function bulkVars(n: number): VarSpec[] {
  return Array.from({ length: n }, (_, i) => ({
    path: `Bulk/Area${Math.floor(i / 100)}/Unit${Math.floor((i % 100) / 10)}/v${i}`,
    type: "real" as const,
    startMs: 300 + (i % 20) * 50,
    intervalMs: 2000 + (i % 5) * 500,
    gen: (_i: number, t: number, r: () => number) => real(i + Math.sin(t / 3000) + r()),
  }));
}

function scenarioFor(id: string, largeTree: number): Scenario {
  const base = SCENARIOS[id] ?? SMALL;
  return id === "t-conveyor" && largeTree > 0 ? { ...base, vars: [...base.vars, ...bulkVars(largeTree)] } : base;
}

const SCENARIOS: Record<string, Scenario> = {
  "t-conveyor": RICH,
  "t-substation": SMALL,
  "t-press": NO_DATA,
  "t-battery": FAILING,
};

// ---- projects ---------------------------------------------------------------------------------

function twin(projectId: string, id: string, name: string, problem: string | null = null): TwinInfo {
  return { id, projectId, name, commitId: problem ? null : `c-${id}`, problem };
}

const PROJECTS: ProjectInfo[] = [
  {
    id: "p-factory",
    name: "Smart Factory",
    description: "Packaging line and press station of hall 2",
    twinsError: null,
    twins: [
      twin("p-factory", "t-conveyor", "ConveyorLine"),
      twin("p-factory", "t-press", "PressStation"),
      twin("p-factory", "t-paint", "PaintShop", "The project has no commit yet. Commit a model in the SysML v2 server first."),
    ],
  },
  {
    id: "p-energy",
    name: "Energy Grid",
    description: null,
    twinsError: null,
    twins: [twin("p-energy", "t-substation", "Substation"), twin("p-energy", "t-battery", "BatteryStorage")],
  },
  {
    id: "p-legacy",
    name: "Legacy Models",
    description: "Imported from the old repository",
    twinsError: "HTTP 403: you are not allowed to read the twins of this project.",
    twins: [],
  },
  { id: "p-empty", name: "Sandbox", description: null, twinsError: null, twins: [] },
];

// ---- simulation -------------------------------------------------------------------------------

interface MockNode {
  info: Omit<NodeInfo, "latest" | "sampleCount">;
  samples: SampleDto[];
  seq: number;
}

class TwinSim {
  readonly nodes = new Map<string, MockNode>();
  state: TwinState = "subscribing";
  message: string | null = null;
  invalidMessages = 0;
  lastInvalid: string | null = null;
  /** Revision of the last emitted update. */
  revision = 0;

  private readonly scenario: Scenario;
  private readonly t0: number;
  private tlStart: number;
  private timelineIdx = 0;
  private invalidIdx = 0;
  private readonly due = new Map<string, { next: number; i: number }>();
  private readonly rnd: () => number;
  private readonly changed = new Set<string>();
  private dirty = false;
  private lastFlush: number;
  private running = true;

  constructor(
    readonly info: TwinInfo,
    now: number,
    private readonly cap: number,
    private readonly emit: (update: TwinUpdate) => void,
    largeTree: number,
  ) {
    this.scenario = scenarioFor(info.id, largeTree);
    this.t0 = now;
    this.tlStart = now;
    this.lastFlush = now;
    this.rnd = rng(info.id);
    this.applyTimeline(now);
  }

  snapshot(): TwinSnapshot {
    return {
      twinId: this.info.id,
      projectId: this.info.projectId,
      name: this.info.name,
      state: this.state,
      message: this.message,
      nodes: this.sortedInfos([...this.nodes.keys()]),
      invalidMessages: this.invalidMessages,
      lastInvalid: this.lastInvalid,
      revision: this.revision,
    };
  }

  goOffline(message: string): void {
    this.running = false;
    this.state = "offline";
    this.message = message;
    this.dirty = true;
  }

  resume(now: number): void {
    this.running = true;
    this.tlStart = now;
    this.timelineIdx = 0;
    for (const d of this.due.values()) d.next = Math.max(d.next, now);
    this.applyTimeline(now);
  }

  tick(now: number): void {
    if (!this.running) {
      this.flush(now);
      return;
    }
    this.applyTimeline(now);
    if (this.state !== "failed" && this.state !== "no_data") {
      const elapsed = now - this.t0;
      for (const spec of this.scenario.vars) this.produceVar(spec, now, elapsed);
      for (const spec of this.scenario.fns) this.produceFn(spec, now, elapsed);
    }
    const inv = this.scenario.invalid;
    while (this.invalidIdx < inv.length && this.t0 + inv[this.invalidIdx].atMs <= now) {
      this.invalidMessages++;
      this.lastInvalid = inv[this.invalidIdx].text;
      this.invalidIdx++;
      this.dirty = true;
    }
    this.flush(now);
  }

  /** Emits the batched changes if there are any. */
  flush(now: number, force = false): void {
    if (!force && now - this.lastFlush < FLUSH_MS) return;
    if (!force && !this.dirty && this.changed.size === 0) return;
    this.lastFlush = now;
    const paths = [...this.changed];
    this.changed.clear();
    this.dirty = false;
    this.emit({
      twinId: this.info.id,
      revision: ++this.revision,
      state: this.state,
      message: this.message,
      nodes: this.sortedInfos(paths),
      invalidMessages: this.invalidMessages,
      lastInvalid: this.lastInvalid,
    });
  }

  nodeInfo(path: string): NodeInfo | null {
    const n = this.nodes.get(path);
    if (!n) return null;
    const latest = n.samples.length > 0 ? n.samples[n.samples.length - 1] : null;
    return { ...n.info, latest, sampleCount: n.seq };
  }

  private sortedInfos(paths: string[]): NodeInfo[] {
    return paths
      .map((p) => this.nodeInfo(p))
      .filter((n): n is NodeInfo => n !== null)
      .sort((a, b) => a.path.split("/").length - b.path.split("/").length);
  }

  private applyTimeline(now: number): void {
    const tl = this.scenario.timeline;
    while (this.timelineIdx < tl.length && this.tlStart + tl[this.timelineIdx].atMs <= now) {
      const e = tl[this.timelineIdx++];
      this.state = e.state;
      this.message = e.message;
      this.dirty = true;
    }
  }

  private ensureNode(path: string, kind: NodeInfo["kind"], valueType: ValueType | null): MockNode {
    const existing = this.nodes.get(path);
    if (existing) return existing;
    const parts = path.split("/");
    for (let i = 1; i < parts.length; i++) this.ensureGroup(parts.slice(0, i).join("/"));
    return this.addNode(path, kind, valueType);
  }

  private ensureGroup(path: string): void {
    if (!this.nodes.has(path)) {
      const parts = path.split("/");
      if (parts.length > 1) this.ensureGroup(parts.slice(0, -1).join("/"));
      this.addNode(path, "group", null);
    }
  }

  private addNode(path: string, kind: NodeInfo["kind"], valueType: ValueType | null): MockNode {
    const parts = path.split("/");
    const node: MockNode = {
      info: {
        path,
        name: parts[parts.length - 1],
        parent: parts.length > 1 ? parts.slice(0, -1).join("/") : null,
        kind,
        valueType,
        warning: null,
      },
      samples: [],
      seq: 0,
    };
    this.nodes.set(path, node);
    this.changed.add(path);
    return node;
  }

  private push(node: MockNode, sample: Omit<SampleDto, "seq">): void {
    node.seq++;
    node.samples.push({ seq: node.seq, ...sample });
    if (node.samples.length > this.cap) node.samples.splice(0, node.samples.length - this.cap);
    this.changed.add(node.info.path);
  }

  private dueFor(path: string, startMs: number): { next: number; i: number } {
    let d = this.due.get(path);
    if (!d) {
      d = { next: this.t0 + startMs, i: 0 };
      this.due.set(path, d);
    }
    return d;
  }

  private produceVar(spec: VarSpec, now: number, elapsed: number): void {
    const d = this.dueFor(spec.path, spec.startMs);
    while (d.next <= now) {
      const node = this.ensureNode(spec.path, "variable", spec.type);
      const value = spec.gen(d.i, d.next - this.t0, this.rnd);
      if (node.info.valueType === "integer" && value.valueType === "real") node.info.valueType = "real";
      this.push(node, {
        timeMs: spec.timeAt ? spec.timeAt(d.i, d.next) : d.next,
        value,
        parameters: null,
      });
      d.next += spec.intervalMs;
      d.i++;
    }
    if (spec.warnAtMs !== undefined && elapsed >= spec.warnAtMs) {
      const node = this.nodes.get(spec.path);
      if (node && node.info.warning === null) {
        node.info.warning = spec.warning ?? "Type changed.";
        this.changed.add(spec.path);
      }
    }
  }

  private produceFn(spec: FnSpec, now: number, _elapsed: number): void {
    const d = this.dueFor(spec.path, spec.startMs);
    while (d.next <= now) {
      const node = this.ensureNode(spec.path, "function", null);
      this.push(node, { timeMs: d.next, value: null, parameters: spec.gen(d.i, this.rnd) });
      d.next += spec.intervalMs;
      d.i++;
    }
  }
}

// ---- backend ----------------------------------------------------------------------------------

const DEFAULT_SETTINGS: Settings = {
  restBaseUrl: "https://structura.example.org/api/",
  restUser: "demo",
  mqttHost: "dt-server.example.org",
  mqttPort: 8883,
  mqttProtocol: "5",
  mqttUseRestLogin: true,
  mqttUser: "",
  mqttUseTls: true,
  mqttCaFile: "",
};

const link = (state: LinkState, message: string | null = null): LinkStatus => ({ state, message });

export class MockBackend implements Backend {
  private settings: Settings = { ...DEFAULT_SETTINGS };
  private restPasswordSet = true;
  private mqttPasswordSet = false;
  private status: ConnectionStatus = { rest: link("disconnected"), mqtt: link("disconnected") };
  private readonly handlers = new Set<(e: AppEvent) => void>();
  private readonly sims = new Map<string, TwinSim>();
  private throttledOnce = false;
  private timer: ReturnType<typeof setInterval> | null = null;
  private connectEpoch = 0;

  private readonly latencyMs: number;
  private readonly latencyByCommand: Partial<Record<CommandName, number>>;
  private readonly largeTree: number;
  private readonly now: () => number;
  private readonly cap: number;
  private readonly tickMs: number;
  private readonly autoTick: boolean;

  constructor(options: MockOptions = {}) {
    this.latencyMs = options.latencyMs ?? 250;
    this.latencyByCommand = options.latencyByCommand ?? {};
    this.largeTree = options.largeTree ?? 0;
    this.now = options.now ?? (() => Date.now());
    this.cap = options.sampleCap ?? SAMPLE_CAP;
    this.tickMs = options.tickMs ?? 50;
    this.autoTick = options.autoTick ?? true;
  }

  // -- test and simulation control --

  /** Advances the simulation to `now` (ms). Called by the timer; tests call it directly. */
  tick(now: number = this.now()): void {
    for (const sim of this.sims.values()) sim.tick(now);
  }

  private startTimer(): void {
    if (this.autoTick && this.timer === null && this.sims.size > 0) {
      this.timer = setInterval(() => this.tick(), this.tickMs);
    }
  }

  private stopTimerIfIdle(): void {
    if (this.timer !== null && this.sims.size === 0) {
      clearInterval(this.timer);
      this.timer = null;
    }
  }

  private async delay(command: CommandName): Promise<void> {
    const ms = this.latencyByCommand[command] ?? this.latencyMs;
    if (ms > 0) await new Promise((r) => setTimeout(r, ms));
    else await Promise.resolve();
  }

  /** Computes the answer now (it throws now), delivers it after the latency of the command. */
  private async reply<T>(command: CommandName, compute: () => T): Promise<T> {
    const value = compute();
    await this.delay(command);
    return value;
  }

  private later(fn: () => void, ms: number): void {
    if (this.latencyMs === 0 && Object.keys(this.latencyByCommand).length === 0) fn();
    else setTimeout(fn, ms);
  }

  private emit(event: AppEvent): void {
    for (const h of [...this.handlers]) {
      try {
        h(event);
      } catch {
        // a broken handler must not stop the others
      }
    }
  }

  private setStatus(rest: LinkStatus, mqtt: LinkStatus): void {
    this.status = { rest, mqtt };
    this.emit({ type: "connection", status: structuredClone(this.status) });
  }

  // -- settings --

  private view(): SettingsView {
    const s = this.settings;
    const warnings: string[] = [];
    if (!s.mqttUseTls) warnings.push("MQTT traffic is not encrypted. User names and values can be read on the network.");
    if (s.mqttUseTls && s.mqttCaFile.trim() === "") warnings.push("No CA file set: the certificates of the operating system are trusted.");
    if (s.restBaseUrl.startsWith("http://")) warnings.push("The REST login is sent without encryption.");
    return {
      settings: { ...s },
      restPasswordSet: this.restPasswordSet,
      mqttPasswordSet: this.mqttPasswordSet,
      passwordStorage: s.restUser === "memory" ? "memory_only" : "keychain",
      warnings,
    };
  }

  async getSettings(): Promise<SettingsView> {
    return this.reply("getSettings", () => this.view());
  }

  async saveSettings(settings: Settings, restPassword: string | null, mqttPassword: string | null): Promise<SettingsView> {
    await this.delay("saveSettings");
    if (!/^https?:\/\/.+/.test(settings.restBaseUrl.trim())) {
      throw err("config", "The REST base URL must start with http:// or https://.");
    }
    if (!Number.isInteger(settings.mqttPort) || settings.mqttPort < 1 || settings.mqttPort > 65535) {
      throw err("config", "The MQTT port must be a number between 1 and 65535.");
    }
    if (settings.mqttHost.trim() === "") throw err("config", "The MQTT host is empty.");
    this.settings = { ...settings };
    if (restPassword !== null) this.restPasswordSet = restPassword !== "";
    if (mqttPassword !== null) this.mqttPasswordSet = mqttPassword !== "";
    return this.view();
  }

  async pickCaFile(): Promise<string | null> {
    await this.delay("pickCaFile");
    return "/etc/ssl/certs/dt-server-ca.pem";
  }

  /** The last export (for tests and without a DOM); `saveExport` also triggers a download where there is a document. */
  lastExport: { name: string; kind: ExportKind; contents: Uint8Array } | null = null;

  async saveExport(suggestedName: string, kind: ExportKind, contents: Uint8Array): Promise<string | null> {
    await this.delay("saveExport");
    const base = suggestedName.split(/[\\/]/).pop()?.trim() || "export";
    const name = base.toLowerCase().endsWith(`.${kind}`) ? base : `${base}.${kind}`;
    this.lastExport = { name, kind, contents: contents.slice() };
    if (typeof document !== "undefined" && typeof URL.createObjectURL === "function") {
      const mime = kind === "png" ? "image/png" : "text/csv";
      const url = URL.createObjectURL(new Blob([contents.slice()], { type: mime }));
      const a = document.createElement("a");
      a.href = url;
      a.download = name;
      a.style.display = "none";
      document.body.appendChild(a);
      a.click();
      a.remove();
      setTimeout(() => URL.revokeObjectURL(url), 0);
    }
    return `/home/user/Downloads/${name}`;
  }

  // -- connection --

  async getStatus(): Promise<ConnectionStatus> {
    return this.reply("getStatus", () => structuredClone(this.status));
  }

  async connect(): Promise<void> {
    const s = this.settings;
    if (s.restBaseUrl.trim() === "") throw err("config", "The REST base URL is empty.");
    if (this.status.rest.state === "connected") return;
    const epoch = ++this.connectEpoch;
    this.setStatus(link("connecting"), link("disconnected"));
    await this.delay("connect");
    if (epoch !== this.connectEpoch) throw err("not_connected", "The connection attempt was cancelled.");
    if (s.restUser === "fail") {
      this.setStatus(link("refused", "HTTP 401: wrong user name or password."), link("disconnected"));
      throw err("unauthorized", "The server rejected the user name or password.");
    }
    if (s.restUser === "down") {
      this.setStatus(link("error", "Connection refused."), link("disconnected"));
      throw err("network", `Could not reach ${s.restBaseUrl}.`);
    }
    this.setStatus(link("connected"), link("connecting"));
    this.later(() => {
      if (epoch !== this.connectEpoch || this.status.rest.state !== "connected") return;
      const user = s.mqttUseRestLogin ? s.restUser : s.mqttUser;
      if (user === "refused") {
        this.setStatus(this.status.rest, link("refused", "The broker refused the login (not authorized)."));
      } else if (s.mqttUseTls && s.mqttCaFile.includes("bad")) {
        this.setStatus(this.status.rest, link("tls_error", "The certificate of the broker is not trusted."));
      } else {
        this.setStatus(this.status.rest, link("connected"));
        const now = this.now();
        for (const sim of this.sims.values()) sim.resume(now);
        this.tick(now);
        for (const sim of this.sims.values()) sim.flush(now, true);
      }
    }, 700);
  }

  async disconnect(): Promise<void> {
    this.connectEpoch++;
    await this.delay("disconnect");
    this.setStatus(link("disconnected"), link("disconnected"));
    const now = this.now();
    for (const sim of this.sims.values()) {
      sim.goOffline("The MQTT connection was closed.");
      sim.flush(now, true);
    }
  }

  // -- projects and twins --

  async listProjects(): Promise<ProjectInfo[]> {
    await this.delay("listProjects");
    if (this.status.rest.state !== "connected") throw err("not_connected", "Not connected to the SysML v2 server.");
    if (this.settings.restUser === "throttle" && !this.throttledOnce) {
      this.throttledOnce = true;
      throw err("throttled", "HTTP 429: too many requests.");
    }
    return structuredClone(PROJECTS);
  }

  async openTwin(projectId: string, twinId: string): Promise<TwinSnapshot> {
    return this.reply("openTwin", () => this.openTwinNow(projectId, twinId));
  }

  private openTwinNow(projectId: string, twinId: string): TwinSnapshot {
    if (this.status.rest.state !== "connected") throw err("not_connected", "Not connected to the SysML v2 server.");
    const info = PROJECTS.find((p) => p.id === projectId)?.twins.find((t) => t.id === twinId);
    if (!info) throw err("not_found", "The twin does not exist in this project.");
    if (info.problem) throw err("config", info.problem);
    const existing = this.sims.get(twinId);
    if (existing) return existing.snapshot();
    const now = this.now();
    const sim = new TwinSim(info, now, this.cap, (update) => this.emit({ type: "twin", update }), this.largeTree);
    if (this.status.mqtt.state !== "connected") sim.goOffline("The MQTT connection is not established.");
    this.sims.set(twinId, sim);
    this.startTimer();
    return sim.snapshot();
  }

  async closeTwin(twinId: string): Promise<void> {
    return this.reply("closeTwin", () => {
      this.sims.delete(twinId);
      this.stopTimerIfIdle();
    });
  }

  async getTwin(twinId: string): Promise<TwinSnapshot> {
    return this.reply("getTwin", () => {
      const sim = this.sims.get(twinId);
      if (!sim) throw err("not_found", "The twin is not open.");
      return sim.snapshot();
    });
  }

  async getSamples(twinId: string, path: string, afterSeq: number, limit: number): Promise<SamplePage> {
    return this.reply("getSamples", () => this.samplesNow(twinId, path, afterSeq, limit));
  }

  private samplesNow(twinId: string, path: string, afterSeq: number, limit: number): SamplePage {
    const node = this.sims.get(twinId)?.nodes.get(path);
    if (!node) throw err("not_found", "The node does not exist.");
    const buf = node.samples;
    if (buf.length === 0) return { samples: [], oldestSeq: 0, newestSeq: 0 };
    const oldestSeq = buf[0].seq;
    const newestSeq = buf[buf.length - 1].seq;
    const from = Math.max(0, afterSeq + 1 - oldestSeq);
    const samples = from >= buf.length ? [] : buf.slice(from, from + Math.max(0, limit));
    return { samples: structuredClone(samples), oldestSeq, newestSeq };
  }

  async subscribe(handler: (event: AppEvent) => void): Promise<() => void> {
    this.handlers.add(handler);
    return () => {
      this.handlers.delete(handler);
    };
  }
}
