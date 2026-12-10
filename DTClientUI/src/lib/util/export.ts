import type { SampleDto } from "../api/types";
import { isoTime } from "./format";

const BOM = "﻿";

/** One CSV field with RFC 4180 quoting: quoted when it holds a comma, quote, CR or LF; quotes doubled. */
function csvField(text: string): string {
  return /[",\r\n]/.test(text) ? `"${text.replace(/"/g, '""')}"` : text;
}

/**
 * The samples as CSV: header `time_utc,time_ms,<label>`, one row per sample, CRLF line ends, UTF-8 BOM
 * (so that Excel detects the encoding). Samples without a value give an empty cell.
 */
export function samplesToCsv(samples: readonly SampleDto[], label: string): string {
  const lines = [["time_utc", "time_ms", label].map(csvField).join(",")];
  for (const s of samples) {
    lines.push([isoTime(s.timeMs), String(s.timeMs), s.value?.text ?? ""].map(csvField).join(","));
  }
  return BOM + lines.join("\r\n") + "\r\n";
}

const pad = (n: number) => String(n).padStart(2, "0");

/** Keeps letters, digits, dot, underscore and hyphen; everything else becomes a hyphen. */
function sanitize(part: string): string {
  return part
    .replace(/[^\p{L}\p{N}._-]+/gu, "-")
    .replace(/-{2,}/g, "-")
    .replace(/^[-.]+|[-.]+$/g, "")
    .slice(0, 60);
}

/** File name suggestion such as `Twin_a-b-c_2026-12-09_140309.png` (local time). */
export function exportFileName(twinName: string, path: string, ext: string, now: Date = new Date()): string {
  const stamp = `${now.getFullYear()}-${pad(now.getMonth() + 1)}-${pad(now.getDate())}_${pad(now.getHours())}${pad(now.getMinutes())}${pad(now.getSeconds())}`;
  const parts = [sanitize(twinName), sanitize(path)].filter((p) => p !== "");
  if (parts.length === 0) parts.push("export");
  return `${parts.join("_")}_${stamp}.${sanitize(ext) || "bin"}`;
}

export interface PngOptions {
  title: string;
  subtitle: string;
  background: string;
  ink: string;
  /** Colour of the subtitle. */
  inkMuted: string;
  font: string;
  /** Device pixels per CSS pixel of the source canvas. */
  scale: number;
}

/**
 * Draws the (transparent) chart canvas on a new canvas with a background and a title line, and
 * returns the PNG bytes. Needs a real canvas, so there is no unit test for it.
 */
export async function composePng(source: HTMLCanvasElement, opts: PngOptions): Promise<Uint8Array> {
  const k = opts.scale > 0 ? opts.scale : 1;
  const head = Math.round(40 * k);
  const out = document.createElement("canvas");
  out.width = source.width;
  out.height = source.height + head;
  const ctx = out.getContext("2d");
  if (!ctx) throw new Error("No 2D canvas available");
  ctx.fillStyle = opts.background;
  ctx.fillRect(0, 0, out.width, out.height);
  ctx.textBaseline = "alphabetic";
  const pad = Math.round(12 * k);
  ctx.fillStyle = opts.ink;
  ctx.font = `600 ${Math.round(14 * k)}px ${opts.font}`;
  ctx.fillText(opts.title, pad, Math.round(18 * k), Math.max(10, out.width - 2 * pad));
  ctx.fillStyle = opts.inkMuted;
  ctx.font = `${Math.round(11 * k)}px ${opts.font}`;
  ctx.fillText(opts.subtitle, pad, Math.round(33 * k), Math.max(10, out.width - 2 * pad));
  ctx.drawImage(source, 0, head);
  const blob = await new Promise<Blob | null>((resolve) => out.toBlob(resolve, "image/png"));
  if (!blob) throw new Error("Could not create the image");
  return new Uint8Array(await blob.arrayBuffer());
}
