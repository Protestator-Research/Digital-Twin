import { describe, expect, it } from "vitest";
import { formatAxisNumber, formatTimeTicks, formatCount, formatDateTime, formatTime, isoTime, linkStateLabel, twinStateLabel, valueTypeLabel } from "./format";

describe("time formatting", () => {
  const ms = new Date(2026, 11, 9, 14, 3, 9, 25).getTime(); // local time
  it("shows local time with milliseconds", () => {
    expect(formatTime(ms)).toBe("14:03:09.025");
    expect(formatDateTime(ms)).toBe("2026-12-09 14:03:09.025");
  });
  it("gives the full ISO time in UTC", () => {
    expect(isoTime(Date.UTC(2026, 11, 9, 14, 3, 9, 25))).toBe("2026-12-09T14:03:09.025Z");
  });
  it("returns an empty string for invalid input", () => {
    expect(formatTime(Number.NaN)).toBe("");
    expect(formatDateTime(Number.NaN)).toBe("");
    expect(isoTime(Number.NaN)).toBe("");
  });
});

describe("labels", () => {
  it("formats counts with a thousands separator", () => {
    expect(formatCount(10000)).toBe("10,000");
  });
  it("has a label for every state", () => {
    expect(valueTypeLabel("rational")).toBe("Rational");
    expect(twinStateLabel("no_data")).toBe("No data");
    expect(linkStateLabel("tls_error")).toBe("TLS error");
  });
});

describe("axis formatting", () => {
  it("formats numbers without locale: dot decimal, no grouping, no float noise", () => {
    expect(formatAxisNumber(1550)).toBe("1550");
    expect(formatAxisNumber(21.3)).toBe("21.3");
    expect(formatAxisNumber(0.1 + 0.2)).toBe("0.3");
    expect(formatAxisNumber(-0)).toBe("0");
    expect(formatAxisNumber(1234567.5)).toBe("1234567.5");
    expect(formatAxisNumber(Number.NaN)).toBe("");
  });
  it("formats time ticks as 24-hour times, with ISO dates for long spans", () => {
    const sec = new Date(2026, 11, 9, 14, 3, 9, 250).getTime() / 1000;
    expect(formatTimeTicks([sec], 5)).toEqual(["14:03:09.250"]);
    expect(formatTimeTicks([sec], 600)).toEqual(["14:03:09"]);
    expect(formatTimeTicks([sec], 3 * 86_400)).toEqual(["2026-12-09 14:03"]);
  });
});
