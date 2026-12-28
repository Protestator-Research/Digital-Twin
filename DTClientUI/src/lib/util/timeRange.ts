import type { SampleDto } from "../api/types";

/** Visible time range in ms since the epoch; `null` = show everything. */
export type TimeWindow = { min: number; max: number } | null;

/** The window never gets narrower than this (data times are whole milliseconds). */
export const MIN_SPAN_MS = 1;

const finite = (n: number) => Number.isFinite(n);

/** First and last time of time-sorted samples; null without samples. */
export function dataExtent(samples: readonly SampleDto[]): { min: number; max: number } | null {
  if (samples.length === 0) return null;
  return { min: samples[0].timeMs, max: samples[samples.length - 1].timeMs };
}

/** The shown range: the window, or the whole data range for `null`. */
export function resolveWindow(win: TimeWindow, dataMin: number, dataMax: number): { min: number; max: number } {
  return win ?? { min: dataMin, max: dataMax };
}

/**
 * Keeps the window inside the data and at least `minSpanMs` wide. The width is kept when the window
 * has to move. A window that covers all data (or data too narrow to zoom into) becomes `null`.
 */
export function clampWindow(win: TimeWindow, dataMin: number, dataMax: number, minSpanMs = MIN_SPAN_MS): TimeWindow {
  if (win === null) return null;
  if (!finite(win.min) || !finite(win.max) || !finite(dataMin) || !finite(dataMax)) return null;
  const dataSpan = dataMax - dataMin;
  if (dataSpan <= minSpanMs) return null;
  const lo = Math.min(win.min, win.max);
  const hi = Math.max(win.min, win.max);
  const span = Math.max(hi - lo, minSpanMs);
  if (span >= dataSpan) return null;
  let min = lo;
  if (min < dataMin) min = dataMin;
  if (min + span > dataMax) min = dataMax - span;
  return { min, max: min + span };
}

/** Moves the window by `deltaMs` (same width), stopped by the data edges. `null` stays `null`. */
export function panWindow(win: TimeWindow, deltaMs: number, dataMin: number, dataMax: number, minSpanMs = MIN_SPAN_MS): TimeWindow {
  if (win === null || !finite(deltaMs)) return win;
  return clampWindow({ min: win.min + deltaMs, max: win.max + deltaMs }, dataMin, dataMax, minSpanMs);
}

/** Moves one edge to `toMs`. The edge cannot cross the other one (minimum width) or leave the data. */
export function resizeWindow(
  win: TimeWindow,
  edge: "min" | "max",
  toMs: number,
  dataMin: number,
  dataMax: number,
  minSpanMs = MIN_SPAN_MS,
): TimeWindow {
  if (!finite(toMs) || !finite(dataMin) || !finite(dataMax) || dataMax - dataMin <= minSpanMs) return null;
  const cur = resolveWindow(win, dataMin, dataMax);
  if (edge === "min") {
    const min = Math.min(Math.max(toMs, dataMin), cur.max - minSpanMs);
    return clampWindow({ min, max: cur.max }, dataMin, dataMax, minSpanMs);
  }
  const max = Math.max(Math.min(toMs, dataMax), cur.min + minSpanMs);
  return clampWindow({ min: cur.min, max }, dataMin, dataMax, minSpanMs);
}

/**
 * Adapts the window to changed data. A window that touched the old right edge (`oldDataMax`)
 * follows the newest value with the same width. Any other window keeps its position in time; if
 * old samples were dropped and its left edge is no longer in the data it keeps its width and slides
 * right to start at the oldest sample. Data not wider than the window gives `null` (show all).
 */
export function followWindow(
  win: TimeWindow,
  oldDataMax: number | null,
  dataMin: number,
  dataMax: number,
  minSpanMs = MIN_SPAN_MS,
): TimeWindow {
  if (win === null) return null;
  if (oldDataMax !== null && win.max >= oldDataMax) {
    return clampWindow({ min: win.min + (dataMax - oldDataMax), max: win.max + (dataMax - oldDataMax) }, dataMin, dataMax, minSpanMs);
  }
  return clampWindow(win, dataMin, dataMax, minSpanMs);
}

/** Zooms around `anchorMs` by `factor` (<1 zooms in, >1 out); the anchor keeps its relative position. */
export function zoomAround(
  win: TimeWindow,
  anchorMs: number,
  factor: number,
  dataMin: number,
  dataMax: number,
  minSpanMs = MIN_SPAN_MS,
): TimeWindow {
  if (!finite(anchorMs) || !finite(factor) || factor <= 0 || dataMax - dataMin <= minSpanMs) return win === null ? null : clampWindow(win, dataMin, dataMax, minSpanMs);
  const cur = resolveWindow(win, dataMin, dataMax);
  const span = cur.max - cur.min;
  const next = Math.min(Math.max(span * factor, minSpanMs), dataMax - dataMin);
  const rel = span > 0 ? Math.min(Math.max((anchorMs - cur.min) / span, 0), 1) : 0.5;
  const min = anchorMs - rel * next;
  return clampWindow({ min, max: min + next }, dataMin, dataMax, minSpanMs);
}

/** Index range [start, end) of the time-sorted samples inside the window (both edges inclusive). */
export function sliceByTime(samples: readonly SampleDto[], win: TimeWindow): { start: number; end: number } {
  if (win === null) return { start: 0, end: samples.length };
  const lower = (t: number, strict: boolean) => {
    let lo = 0;
    let hi = samples.length;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (strict ? samples[mid].timeMs <= t : samples[mid].timeMs < t) lo = mid + 1;
      else hi = mid;
    }
    return lo;
  };
  const start = lower(win.min, false);
  const end = lower(win.max, true);
  return { start, end: Math.max(start, end) };
}

/** Position of `ms` in [min, max] as 0..1 (clamped). 0 for an empty range. */
export function fractionOf(ms: number, min: number, max: number): number {
  if (!(max > min)) return 0;
  return Math.min(Math.max((ms - min) / (max - min), 0), 1);
}

/** Time at `fraction` (clamped to 0..1) of [min, max]. */
export function msAt(fraction: number, min: number, max: number): number {
  return min + Math.min(Math.max(fraction, 0), 1) * (max - min);
}
