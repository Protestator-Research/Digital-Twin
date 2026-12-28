// TypeScript mirror of core/src/model.rs and core/src/error.rs.
// Uuid is a string, u64/i64/f64 are numbers, Option<T> is `T | null`.

export type MqttProtocol = "3.1.1" | "5";

export interface Settings {
  /** Full base URL of the SysML v2 server. */
  restBaseUrl: string;
  restUser: string;
  mqttHost: string;
  mqttPort: number;
  mqttProtocol: MqttProtocol;
  /** MQTT logs in with the REST user and password. */
  mqttUseRestLogin: boolean;
  /** Only used if mqttUseRestLogin is false. */
  mqttUser: string;
  mqttUseTls: boolean;
  /** Empty = trust the roots of the operating system. */
  mqttCaFile: string;
}

export type PasswordStorage = "keychain" | "memory_only";

export interface SettingsView {
  settings: Settings;
  restPasswordSet: boolean;
  mqttPasswordSet: boolean;
  passwordStorage: PasswordStorage;
  warnings: string[];
}

export type LinkState =
  | "disconnected"
  | "connecting"
  | "connected"
  | "refused"
  | "tls_error"
  | "error";

export interface LinkStatus {
  state: LinkState;
  message: string | null;
}

export interface ConnectionStatus {
  rest: LinkStatus;
  mqtt: LinkStatus;
}

export interface TwinInfo {
  id: string;
  projectId: string;
  name: string;
  commitId: string | null;
  /** null = can be opened; otherwise the reason why not. */
  problem: string | null;
}

export interface ProjectInfo {
  id: string;
  name: string;
  description: string | null;
  twins: TwinInfo[];
  /** The twins of this project could not be loaded. */
  twinsError: string | null;
}

export type ValueType = "real" | "integer" | "boolean" | "rational" | "complex" | "string";

export interface ValueDto {
  valueType: ValueType;
  /** For display. */
  text: string;
  /** For charts; null for string, complex and non-finite values. */
  number: number | null;
}

export interface ParameterDto {
  name: string;
  value: ValueDto;
}

export interface SampleDto {
  /** Per node, starts at 1, +1 per accepted sample. */
  seq: number;
  /** Unix milliseconds UTC. */
  timeMs: number;
  /** Set for variable samples. */
  value: ValueDto | null;
  /** Set for function-call samples. */
  parameters: ParameterDto[] | null;
}

export interface SamplePage {
  samples: SampleDto[];
  /** 0 when the node has no samples. */
  oldestSeq: number;
  /** 0 when the node has no samples. */
  newestSeq: number;
}

export type NodeKind = "group" | "variable" | "function";

export interface NodeInfo {
  /** Relative to the twin, levels separated by '/'; unique id of the node. */
  path: string;
  /** Last level of the path. */
  name: string;
  /** Path of the parent, null for a root. */
  parent: string | null;
  kind: NodeKind;
  /** Variables only. */
  valueType: ValueType | null;
  latest: SampleDto | null;
  /** Total accepted samples (= seq of latest). */
  sampleCount: number;
  warning: string | null;
}

export type TwinState = "offline" | "subscribing" | "loading" | "live" | "no_data" | "failed";

export interface TwinSnapshot {
  twinId: string;
  projectId: string;
  name: string;
  state: TwinState;
  message: string | null;
  /** All nodes, parents before children. */
  nodes: NodeInfo[];
  invalidMessages: number;
  lastInvalid: string | null;
  /** Revision of the last update emitted before this snapshot was taken; the snapshot contains everything up to it. */
  revision: number;
}

export interface TwinUpdate {
  twinId: string;
  /** Previous revision of the twin + 1. A full resync update carries the current revision. */
  revision: number;
  state: TwinState;
  message: string | null;
  /** Nodes that are new or changed since the previous update, parents before children. */
  nodes: NodeInfo[];
  invalidMessages: number;
  lastInvalid: string | null;
}

export type AppEvent =
  | { type: "connection"; status: ConnectionStatus }
  | { type: "twin"; update: TwinUpdate };

export type BackendErrorKind =
  | "config"
  | "not_connected"
  | "unauthorized"
  | "throttled"
  | "network"
  | "tls"
  | "server"
  | "invalid_response"
  | "not_found"
  | "storage"
  | "internal";

export interface BackendError {
  kind: BackendErrorKind;
  message: string;
}

/** What an export contains; decides the file extension and the filter of the save dialog. */
export type ExportKind = "png" | "csv";
