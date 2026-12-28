import { describe, expect, it } from "vitest";
import type { SampleDto } from "../api/types";
import { exportFileName, samplesToCsv } from "./export";

const s = (timeMs: number, text: string | null): SampleDto => ({
  seq: timeMs,
  timeMs,
  value: text === null ? null : { valueType: "real", text, number: Number(text) },
  parameters: null,
});

describe("samplesToCsv", () => {
  it("writes BOM, header and CRLF rows with UTC time", () => {
    const csv = samplesToCsv([s(Date.UTC(2026, 11, 9, 14, 3, 9, 25), "1.5"), s(0, "-2")], "temp");
    const t0 = Date.UTC(2026, 11, 9, 14, 3, 9, 25);
    expect(csv).toBe(`\uFEFFtime_utc,time_ms,temp\r\n2026-12-09T14:03:09.025Z,${t0},1.5\r\n1970-01-01T00:00:00.000Z,0,-2\r\n`);
  });
  it("gives only the header for no samples", () => {
    expect(samplesToCsv([], "x")).toBe("﻿time_utc,time_ms,x\r\n");
  });
  it("leaves the cell empty for a sample without value", () => {
    expect(samplesToCsv([s(0, null)], "x")).toContain("1970-01-01T00:00:00.000Z,0,\r\n");
  });
  it("quotes labels and values per RFC 4180", () => {
    expect(samplesToCsv([], 'a,"b"')).toBe('﻿time_utc,time_ms,"a,""b"""\r\n');
    expect(samplesToCsv([s(0, "1,5")], "x")).toContain(',"1,5"\r\n');
    expect(samplesToCsv([s(0, "a\nb")], "x")).toContain(',"a\nb"\r\n');
    expect(samplesToCsv([], "line\r\nbreak")).toBe('﻿time_utc,time_ms,"line\r\nbreak"\r\n');
  });
});

describe("exportFileName", () => {
  const now = new Date(2026, 11, 9, 14, 3, 9);
  it("builds a timestamped name", () => {
    expect(exportFileName("Twin", "a/b/c", "png", now)).toBe("Twin_a-b-c_2026-12-09_140309.png");
    expect(exportFileName("Twin", "a/b/c", "csv", now)).toBe("Twin_a-b-c_2026-12-09_140309.csv");
  });
  it("replaces forbidden characters and path tricks", () => {
    expect(exportFileName('My "Twin": 1', "../../etc/passwd", "csv", now)).toBe("My-Twin-1_etc-passwd_2026-12-09_140309.csv");
    expect(exportFileName("a\\b*c?", "x|y<z>", "png", now)).toBe("a-b-c_x-y-z_2026-12-09_140309.png");
  });
  it("keeps letters of other scripts", () => {
    expect(exportFileName("Zwilling Müller", "Größe", "png", now)).toBe("Zwilling-Müller_Größe_2026-12-09_140309.png");
  });
  it("falls back when nothing usable is left", () => {
    expect(exportFileName("", "///", "png", now)).toBe("export_2026-12-09_140309.png");
  });
  it("shortens very long names", () => {
    const name = exportFileName("t".repeat(500), "p".repeat(500), "png", now);
    expect(name.length).toBeLessThan(160);
    expect(name.endsWith("_2026-12-09_140309.png")).toBe(true);
  });
});
