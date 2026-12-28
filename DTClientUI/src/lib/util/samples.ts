import type { NodeInfo, SampleDto, ValueType } from "../api/types";

/** The core keeps this many samples per node; the UI buffer has the same cap. */
export const SAMPLE_CAP = 10_000;

/**
 * Appends samples with seq above the newest buffered one (older or duplicate ones are ignored) and
 * drops the oldest beyond `cap`. Mutates `buffer`; returns how many samples were added and how many
 * were dropped from the front.
 */
export function appendSamples(
  buffer: SampleDto[],
  incoming: readonly SampleDto[],
  cap = SAMPLE_CAP,
): { added: number; dropped: number } {
  let last = buffer.length > 0 ? buffer[buffer.length - 1].seq : 0;
  let added = 0;
  for (const s of incoming) {
    if (s.seq <= last) continue;
    buffer.push(s);
    last = s.seq;
    added++;
  }
  let dropped = 0;
  if (buffer.length > cap) {
    dropped = buffer.length - cap;
    buffer.splice(0, dropped);
  }
  return { added, dropped };
}

export function newestSeq(buffer: readonly SampleDto[]): number {
  return buffer.length > 0 ? buffer[buffer.length - 1].seq : 0;
}

const NUMERIC: readonly ValueType[] = ["real", "integer", "boolean", "rational"];

/** Charts need numeric samples: Real, Integer, Boolean and Rational variables. */
export function isChartable(node: NodeInfo | null | undefined): boolean {
  return !!node && node.kind === "variable" && node.valueType !== null && NUMERIC.includes(node.valueType);
}

/** Steps for Boolean and Integer, plain lines otherwise. */
export function isStepped(valueType: ValueType | null): boolean {
  return valueType === "boolean" || valueType === "integer";
}

/** The samples ordered by time (stable); the same array if they already are. The publisher's clock may go backwards. */
export function sortedByTime(samples: readonly SampleDto[]): readonly SampleDto[] {
  for (let i = 1; i < samples.length; i++) {
    if (samples[i].timeMs < samples[i - 1].timeMs) {
      return [...samples].sort((a, b) => a.timeMs - b.timeMs || a.seq - b.seq);
    }
  }
  return samples;
}

/** uPlot data: x in seconds ascending, y as numbers or null for gaps. Pass time-sorted samples. */
export function buildSeries(samples: readonly SampleDto[]): [number[], (number | null)[]] {
  const xs = new Array<number>(samples.length);
  const ys = new Array<number | null>(samples.length);
  for (let i = 0; i < samples.length; i++) {
    xs[i] = samples[i].timeMs / 1000;
    ys[i] = samples[i].value?.number ?? null;
  }
  return [xs, ys];
}

/** Parameter names in order of first appearance. */
export function parameterNames(samples: readonly SampleDto[]): string[] {
  const names: string[] = [];
  const seen = new Set<string>();
  for (const s of samples) {
    for (const p of s.parameters ?? []) {
      if (!seen.has(p.name)) {
        seen.add(p.name);
        names.push(p.name);
      }
    }
  }
  return names;
}

export function parameterText(sample: SampleDto, name: string): string {
  return sample.parameters?.find((p) => p.name === name)?.value.text ?? "";
}

/** Visible window of a fixed-height virtual list. */
export function visibleWindow(
  scrollTop: number,
  viewportHeight: number,
  rowHeight: number,
  total: number,
  overscan = 6,
): { start: number; end: number } {
  const start = Math.max(0, Math.floor(scrollTop / rowHeight) - overscan);
  const end = Math.min(total, Math.ceil((scrollTop + viewportHeight) / rowHeight) + overscan);
  return { start, end: Math.max(start, end) };
}

export function isAtBottom(scrollTop: number, clientHeight: number, scrollHeight: number, slack = 4): boolean {
  return scrollHeight - scrollTop - clientHeight <= slack;
}
