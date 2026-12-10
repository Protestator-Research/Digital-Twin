import { describe, expect, it } from "vitest";
import type { NodeInfo, SampleDto } from "../api/types";
import {
  appendSamples,
  buildSeries,
  isAtBottom,
  isChartable,
  isStepped,
  newestSeq,
  parameterNames,
  parameterText,
  sortedByTime,
  visibleWindow,
} from "./samples";

const s = (seq: number, n: number | null = seq): SampleDto => ({
  seq,
  timeMs: 1000 * seq,
  value: { valueType: "real", text: String(n), number: n },
  parameters: null,
});

describe("appendSamples", () => {
  it("appends in order and ignores old or duplicate seq", () => {
    const buf: SampleDto[] = [];
    expect(appendSamples(buf, [s(1), s(2), s(3)])).toEqual({ added: 3, dropped: 0 });
    expect(appendSamples(buf, [s(2), s(3), s(4)])).toEqual({ added: 1, dropped: 0 });
    expect(buf.map((x) => x.seq)).toEqual([1, 2, 3, 4]);
    expect(newestSeq(buf)).toBe(4);
  });
  it("accepts a gap in seq (the core dropped samples)", () => {
    const buf = [s(1)];
    appendSamples(buf, [s(50), s(51)]);
    expect(buf.map((x) => x.seq)).toEqual([1, 50, 51]);
  });
  it("drops the oldest samples above the cap", () => {
    const buf: SampleDto[] = [];
    const r = appendSamples(buf, Array.from({ length: 12 }, (_, i) => s(i + 1)), 10);
    expect(r).toEqual({ added: 12, dropped: 2 });
    expect(buf).toHaveLength(10);
    expect(buf[0].seq).toBe(3);
    expect(newestSeq(buf)).toBe(12);
  });
  it("newestSeq of an empty buffer is 0", () => {
    expect(newestSeq([])).toBe(0);
  });
});

describe("chart helpers", () => {
  const nodeOf = (kind: NodeInfo["kind"], valueType: NodeInfo["valueType"]): NodeInfo => ({
    path: "a",
    name: "a",
    parent: null,
    kind,
    valueType,
    latest: null,
    sampleCount: 0,
    warning: null,
  });
  it("offers charts for numeric variables only", () => {
    for (const t of ["real", "integer", "boolean", "rational"] as const) expect(isChartable(nodeOf("variable", t))).toBe(true);
    for (const t of ["string", "complex"] as const) expect(isChartable(nodeOf("variable", t))).toBe(false);
    expect(isChartable(nodeOf("function", null))).toBe(false);
    expect(isChartable(nodeOf("group", null))).toBe(false);
    expect(isChartable(null)).toBe(false);
  });
  it("steps Boolean and Integer", () => {
    expect(isStepped("boolean")).toBe(true);
    expect(isStepped("integer")).toBe(true);
    expect(isStepped("real")).toBe(false);
    expect(isStepped(null)).toBe(false);
  });
  it("builds uPlot data in seconds with gaps for missing numbers", () => {
    const [xs, ys] = buildSeries([s(1, 2.5), s(2, null)]);
    expect(xs).toEqual([1, 2]);
    expect(ys).toEqual([2.5, null]);
  });
});

describe("sortedByTime", () => {
  it("returns the same array if the times are ascending", () => {
    const a = [s(1), s(2), s(3)];
    expect(sortedByTime(a)).toBe(a);
  });
  it("sorts a series whose clock went backwards, stable by seq", () => {
    const back = { ...s(3), timeMs: 1500 };
    const out = sortedByTime([s(1), s(2), back, s(4)]);
    expect(out.map((x) => x.seq)).toEqual([1, 3, 2, 4]);
    expect(buildSeries(out)[0]).toEqual([1, 1.5, 2, 4]);
  });
});

describe("function calls", () => {
  const call = (seq: number, params: [string, string][]): SampleDto => ({
    seq,
    timeMs: seq,
    value: null,
    parameters: params.map(([name, text]) => ({ name, value: { valueType: "string", text, number: null } })),
  });
  it("collects parameter names in order of first appearance", () => {
    expect(parameterNames([call(1, [["a", "1"], ["b", "2"]]), call(2, [["c", "3"], ["a", "4"]])])).toEqual(["a", "b", "c"]);
  });
  it("reads a parameter value or an empty string", () => {
    const c = call(1, [["a", "x"]]);
    expect(parameterText(c, "a")).toBe("x");
    expect(parameterText(c, "zz")).toBe("");
  });
});

describe("virtual list", () => {
  it("computes the window with overscan", () => {
    expect(visibleWindow(0, 100, 10, 1000, 2)).toEqual({ start: 0, end: 12 });
    expect(visibleWindow(500, 100, 10, 1000, 2)).toEqual({ start: 48, end: 62 });
  });
  it("stays inside the list", () => {
    expect(visibleWindow(9990, 100, 10, 1000, 5)).toEqual({ start: 994, end: 1000 });
    expect(visibleWindow(0, 100, 10, 0)).toEqual({ start: 0, end: 0 });
  });
  it("detects the bottom with a little slack", () => {
    expect(isAtBottom(900, 100, 1000)).toBe(true);
    expect(isAtBottom(897, 100, 1000)).toBe(true);
    expect(isAtBottom(800, 100, 1000)).toBe(false);
  });
});
