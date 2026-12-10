import { describe, expect, it } from "vitest";
import type { SampleDto } from "../api/types";
import { appendSamples } from "./samples";
import {
  clampWindow,
  dataExtent,
  followWindow,
  fractionOf,
  msAt,
  panWindow,
  resizeWindow,
  resolveWindow,
  sliceByTime,
  zoomAround,
} from "./timeRange";

const at = (seq: number, timeMs: number): SampleDto => ({
  seq,
  timeMs,
  value: { valueType: "real", text: String(seq), number: seq },
  parameters: null,
});

describe("clampWindow", () => {
  it("keeps a window inside the data", () => {
    expect(clampWindow({ min: 200, max: 400 }, 0, 1000)).toEqual({ min: 200, max: 400 });
  });
  it("slides a window back in with the same width", () => {
    expect(clampWindow({ min: -100, max: 100 }, 0, 1000)).toEqual({ min: 0, max: 200 });
    expect(clampWindow({ min: 900, max: 1100 }, 0, 1000)).toEqual({ min: 800, max: 1000 });
  });
  it("turns a window that covers everything into null", () => {
    expect(clampWindow({ min: -5, max: 2000 }, 0, 1000)).toBeNull();
    expect(clampWindow({ min: 0, max: 1000 }, 0, 1000)).toBeNull();
  });
  it("enforces the minimum span and swaps reversed edges", () => {
    expect(clampWindow({ min: 500, max: 500 }, 0, 1000, 10)).toEqual({ min: 500, max: 510 });
    expect(clampWindow({ min: 600, max: 400 }, 0, 1000)).toEqual({ min: 400, max: 600 });
    expect(clampWindow({ min: 995, max: 995 }, 0, 1000, 10)).toEqual({ min: 990, max: 1000 });
  });
  it("returns null without a usable data range or for null/NaN", () => {
    expect(clampWindow(null, 0, 1000)).toBeNull();
    expect(clampWindow({ min: 1, max: 2 }, 5, 5)).toBeNull();
    expect(clampWindow({ min: 1, max: 2 }, 5, 5.5, 1)).toBeNull();
    expect(clampWindow({ min: Number.NaN, max: 2 }, 0, 10)).toBeNull();
  });
});

describe("panWindow", () => {
  it("moves with the same width and stops at the edges", () => {
    expect(panWindow({ min: 100, max: 300 }, 50, 0, 1000)).toEqual({ min: 150, max: 350 });
    expect(panWindow({ min: 100, max: 300 }, -500, 0, 1000)).toEqual({ min: 0, max: 200 });
    expect(panWindow({ min: 100, max: 300 }, 5000, 0, 1000)).toEqual({ min: 800, max: 1000 });
  });
  it("leaves null alone", () => {
    expect(panWindow(null, 50, 0, 1000)).toBeNull();
  });
});

describe("resizeWindow", () => {
  it("moves the left and right edge", () => {
    expect(resizeWindow({ min: 200, max: 600 }, "min", 100, 0, 1000)).toEqual({ min: 100, max: 600 });
    expect(resizeWindow({ min: 200, max: 600 }, "max", 800, 0, 1000)).toEqual({ min: 200, max: 800 });
  });
  it("starts from the full range when the window is null", () => {
    expect(resizeWindow(null, "min", 300, 0, 1000)).toEqual({ min: 300, max: 1000 });
    expect(resizeWindow(null, "max", 300, 0, 1000)).toEqual({ min: 0, max: 300 });
  });
  it("cannot cross the other edge", () => {
    expect(resizeWindow({ min: 200, max: 600 }, "min", 900, 0, 1000, 20)).toEqual({ min: 580, max: 600 });
    expect(resizeWindow({ min: 200, max: 600 }, "max", 0, 0, 1000, 20)).toEqual({ min: 200, max: 220 });
  });
  it("returns to null when the edge goes back to the data edge", () => {
    expect(resizeWindow({ min: 200, max: 1000 }, "min", -50, 0, 1000)).toBeNull();
  });
});

describe("followWindow", () => {
  it("moves a window at the right edge with new values, keeping the width", () => {
    expect(followWindow({ min: 700, max: 1000 }, 1000, 0, 1200)).toEqual({ min: 900, max: 1200 });
  });
  it("leaves a window away from the right edge unchanged", () => {
    expect(followWindow({ min: 300, max: 600 }, 1000, 0, 1200)).toEqual({ min: 300, max: 600 });
  });
  it("keeps null", () => {
    expect(followWindow(null, 1000, 0, 1200)).toBeNull();
  });
  it("does not follow without an old right edge", () => {
    expect(followWindow({ min: 300, max: 600 }, null, 0, 1200)).toEqual({ min: 300, max: 600 });
  });
  it("stays at the right edge over many appends, also with the cap dropping old samples", () => {
    const buf: SampleDto[] = [];
    appendSamples(buf, Array.from({ length: 10 }, (_, i) => at(i + 1, (i + 1) * 100)), 10);
    let ext = dataExtent(buf)!;
    let win: ReturnType<typeof clampWindow> = { min: ext.max - 300, max: ext.max };
    for (let seq = 11; seq <= 40; seq++) {
      const old = ext.max;
      appendSamples(buf, [at(seq, seq * 100)], 10);
      ext = dataExtent(buf)!;
      win = followWindow(win, old, ext.min, ext.max);
      expect(win).toEqual({ min: ext.max - 300, max: ext.max });
    }
  });
  it("slides a resting window right, keeping its width, when old samples fall out", () => {
    // data now starts at 500; the window [300, 800] lost its left part
    expect(followWindow({ min: 300, max: 800 }, 2000, 500, 2100)).toEqual({ min: 500, max: 1000 });
  });
  it("keeps the width of a parked window while old samples drop one by one, then collapses to null", () => {
    // data 0..100 s, window parked at [20 s, 30 s]; 1 s dropped at the front per update
    let dataMin = 0;
    const dataMax = 100_000;
    let win: ReturnType<typeof clampWindow> = { min: 20_000, max: 30_000 };
    let steps = 0;
    while (win !== null && steps < 200) {
      dataMin += 1000;
      steps++;
      win = followWindow(win, dataMax, dataMin, dataMax);
      if (win !== null) {
        expect(win.max - win.min).toBe(10_000);
        expect(win.min).toBeGreaterThanOrEqual(dataMin);
      }
    }
    // the window stays at 20..30 s until 20 s are gone, then slides; null once data is only 10 s wide
    expect(steps).toBe(90);
    expect(win).toBeNull();
  });
  it("keeps a resting window when an older sample is inserted in the middle (dataMax unchanged)", () => {
    expect(followWindow({ min: 300, max: 600 }, 1000, 0, 1000)).toEqual({ min: 300, max: 600 });
    expect(followWindow({ min: 700, max: 1000 }, 1000, 0, 1000)).toEqual({ min: 700, max: 1000 });
  });
  it("works with epoch-sized millisecond values", () => {
    const t0 = 1.8e12;
    expect(followWindow({ min: t0 + 700, max: t0 + 1000 }, t0 + 1000, t0, t0 + 1200)).toEqual({ min: t0 + 900, max: t0 + 1200 });
    expect(followWindow({ min: t0 + 300, max: t0 + 800 }, t0 + 2000, t0 + 500, t0 + 2100)).toEqual({ min: t0 + 500, max: t0 + 1000 });
    expect(followWindow({ min: t0, max: t0 + 1000 }, t0 + 2000, t0 + 600, t0 + 1100)).toBeNull();
  });
  it("moves a window that left the data entirely to the oldest samples", () => {
    expect(followWindow({ min: 100, max: 200 }, 2000, 500, 2100, 10)).toEqual({ min: 500, max: 600 });
  });
  it("becomes null when the stuck window is wider than the remaining data", () => {
    expect(followWindow({ min: 0, max: 1000 }, 1000, 600, 1100)).toBeNull();
  });
  it("copes with the clock going backwards (new max below the old one)", () => {
    expect(followWindow({ min: 700, max: 1000 }, 1000, 0, 900)).toEqual({ min: 600, max: 900 });
  });
});

describe("zoomAround", () => {
  it("zooms in keeping the anchor at its relative position", () => {
    const w = zoomAround(null, 250, 0.5, 0, 1000)!;
    expect(w.max - w.min).toBe(500);
    expect((250 - w.min) / (w.max - w.min)).toBeCloseTo(0.25);
  });
  it("zooms out up to the whole data (null)", () => {
    expect(zoomAround({ min: 400, max: 600 }, 500, 100, 0, 1000)).toBeNull();
    expect(zoomAround({ min: 400, max: 600 }, 500, 2, 0, 1000)).toEqual({ min: 300, max: 700 });
  });
  it("respects the minimum span", () => {
    const w = zoomAround({ min: 400, max: 420 }, 410, 0.01, 0, 1000, 10)!;
    expect(w.max - w.min).toBe(10);
  });
  it("is stopped by the data edges", () => {
    expect(zoomAround(null, 0, 0.5, 0, 1000)).toEqual({ min: 0, max: 500 });
    expect(zoomAround(null, 1000, 0.5, 0, 1000)).toEqual({ min: 500, max: 1000 });
  });
  it("ignores bad factors and untouchable data", () => {
    expect(zoomAround(null, 5, 0, 0, 1000)).toBeNull();
    expect(zoomAround(null, 5, 0.5, 7, 7)).toBeNull();
  });
});

describe("sliceByTime", () => {
  const s = [at(1, 100), at(2, 200), at(3, 200), at(4, 300), at(5, 400)];
  it("returns everything for null", () => {
    expect(sliceByTime(s, null)).toEqual({ start: 0, end: 5 });
  });
  it("includes both edges and equal times", () => {
    expect(sliceByTime(s, { min: 200, max: 300 })).toEqual({ start: 1, end: 4 });
    expect(sliceByTime(s, { min: 201, max: 299 })).toEqual({ start: 3, end: 3 });
  });
  it("handles windows beyond the data", () => {
    expect(sliceByTime(s, { min: 0, max: 50 })).toEqual({ start: 0, end: 0 });
    expect(sliceByTime(s, { min: 500, max: 600 })).toEqual({ start: 5, end: 5 });
    expect(sliceByTime(s, { min: 0, max: 9999 })).toEqual({ start: 0, end: 5 });
  });
  it("handles no samples and one sample", () => {
    expect(sliceByTime([], { min: 0, max: 10 })).toEqual({ start: 0, end: 0 });
    expect(sliceByTime([], null)).toEqual({ start: 0, end: 0 });
    expect(sliceByTime([at(1, 5)], { min: 5, max: 5 })).toEqual({ start: 0, end: 1 });
  });
});

describe("data extent and degenerate data", () => {
  it("has no extent without samples", () => {
    expect(dataExtent([])).toBeNull();
  });
  it("has a zero-width extent for one sample, which cannot be zoomed", () => {
    const ext = dataExtent([at(1, 500)])!;
    expect(ext).toEqual({ min: 500, max: 500 });
    expect(clampWindow({ min: 400, max: 600 }, ext.min, ext.max)).toBeNull();
    expect(resizeWindow(null, "min", 500, ext.min, ext.max)).toBeNull();
    expect(zoomAround(null, 500, 0.5, ext.min, ext.max)).toBeNull();
  });
  it("treats samples all at the same time like one sample", () => {
    const same = [at(1, 700), at(2, 700), at(3, 700)];
    const ext = dataExtent(same)!;
    expect(ext.max - ext.min).toBe(0);
    expect(followWindow({ min: 600, max: 700 }, 700, ext.min, ext.max)).toBeNull();
    expect(sliceByTime(same, { min: 700, max: 700 })).toEqual({ start: 0, end: 3 });
  });
  it("resolves null to the full range", () => {
    expect(resolveWindow(null, 1, 9)).toEqual({ min: 1, max: 9 });
    expect(resolveWindow({ min: 2, max: 3 }, 1, 9)).toEqual({ min: 2, max: 3 });
  });
});

describe("fraction and ms conversion", () => {
  it("converts both ways and clamps", () => {
    expect(fractionOf(250, 0, 1000)).toBe(0.25);
    expect(fractionOf(-5, 0, 1000)).toBe(0);
    expect(fractionOf(5000, 0, 1000)).toBe(1);
    expect(fractionOf(5, 3, 3)).toBe(0);
    expect(msAt(0.25, 0, 1000)).toBe(250);
    expect(msAt(2, 0, 1000)).toBe(1000);
    expect(msAt(-1, 100, 1000)).toBe(100);
  });
});
