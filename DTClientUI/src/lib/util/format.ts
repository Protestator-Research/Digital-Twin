import type { LinkState, TwinState, ValueType } from "../api/types";

const pad = (n: number, w = 2) => String(n).padStart(w, "0");

/** Local time with milliseconds, e.g. 14:03:09.250. Empty for invalid input. */
export function formatTime(ms: number): string {
  const d = new Date(ms);
  if (Number.isNaN(d.getTime())) return "";
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}.${pad(d.getMilliseconds(), 3)}`;
}

/** Local date and time with milliseconds, e.g. 2026-12-09 14:03:09.250. */
export function formatDateTime(ms: number): string {
  const d = new Date(ms);
  if (Number.isNaN(d.getTime())) return "";
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${formatTime(ms)}`;
}

/** Full ISO 8601 time in UTC, for tooltips. */
export function isoTime(ms: number): string {
  const d = new Date(ms);
  return Number.isNaN(d.getTime()) ? "" : d.toISOString();
}

export function formatCount(n: number): string {
  return n.toLocaleString("en-US");
}

const TYPE_LABELS: Record<ValueType, string> = {
  real: "Real",
  integer: "Integer",
  boolean: "Boolean",
  rational: "Rational",
  complex: "Complex",
  string: "String",
};

export function valueTypeLabel(t: ValueType): string {
  return TYPE_LABELS[t];
}

const TWIN_STATE_LABELS: Record<TwinState, string> = {
  offline: "Offline",
  subscribing: "Subscribing",
  loading: "Loading",
  live: "Live",
  no_data: "No data",
  failed: "Failed",
};

export function twinStateLabel(s: TwinState): string {
  return TWIN_STATE_LABELS[s];
}

const LINK_LABELS: Record<LinkState, string> = {
  disconnected: "Disconnected",
  connecting: "Connecting",
  connected: "Connected",
  refused: "Login refused",
  tls_error: "TLS error",
  error: "Error",
};

export function linkStateLabel(s: LinkState): string {
  return LINK_LABELS[s];
}

/** Number for chart axes: dot as decimal separator, no grouping, no floating point noise (locale independent). */
export function formatAxisNumber(v: number): string {
  if (!Number.isFinite(v)) return "";
  const r = Number(v.toPrecision(10));
  return Object.is(r, -0) ? "0" : String(r);
}

/** Labels of the time axis from tick positions in seconds: ISO dates, 24-hour times. */
export function formatTimeTicks(splits: readonly number[], spanSeconds: number): string[] {
  return splits.map((sec) => {
    const ms = sec * 1000;
    if (spanSeconds <= 10) return formatTime(Math.round(ms));
    if (spanSeconds <= 86_400) return formatTime(Math.round(ms)).slice(0, 8);
    return formatDateTime(Math.round(ms)).slice(0, 16);
  });
}
