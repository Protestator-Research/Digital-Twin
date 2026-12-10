<script lang="ts">
  import { onMount, untrack } from "svelte";
  import type { SampleDto, ValueType } from "../api/types";
  import { theme } from "../stores/theme.svelte";
  import { formatDateTime } from "../util/format";
  import { isStepped } from "../util/samples";
  import {
    dataExtent,
    fractionOf,
    msAt,
    panWindow,
    resizeWindow,
    resolveWindow,
    type TimeWindow,
  } from "../util/timeRange";

  /**
   * Overview of the whole history with a window on it. The window is `null` while everything is shown.
   * `samples` must be sorted by time; `version` changes whenever they were changed in place.
   */
  let {
    samples,
    version,
    window: win = $bindable(null),
    valueType,
  }: { samples: readonly SampleDto[]; version: number; window: TimeWindow; valueType: ValueType | null } = $props();

  const STEP = 0.02;
  const BIG_STEP = 0.1;

  let track: HTMLDivElement;
  let canvas: HTMLCanvasElement;

  const ext = $derived.by(() => {
    void version;
    return dataExtent(samples);
  });
  /** Zooming needs a data range with a width. */
  const span = $derived(ext ? ext.max - ext.min : 0);
  const usable = $derived(ext !== null && span > 0);
  const shown = $derived(ext ? resolveWindow(win, ext.min, ext.max) : null);
  const left = $derived(ext && shown && usable ? fractionOf(shown.min, ext.min, ext.max) * 100 : 0);
  const right = $derived(ext && shown && usable ? 100 - fractionOf(shown.max, ext.min, ext.max) * 100 : 0);
  /**
   * Visual box of the window: at least MIN_BOX_PX wide so that both handles and a bit of the middle can be
   * grabbed, centred on the real range and kept inside the track. Only the drawing is padded; the window,
   * the ARIA values and the dragging use the real range.
   */
  const MIN_BOX_PX = 22;
  let trackW = $state(0);
  const box = $derived.by(() => {
    const realPx = ((100 - left - right) / 100) * trackW;
    if (trackW <= MIN_BOX_PX || realPx >= MIN_BOX_PX) return { left, right };
    const centre = ((left + (100 - right)) / 200) * trackW;
    const lo = Math.min(Math.max(centre - MIN_BOX_PX / 2, 0), trackW - MIN_BOX_PX);
    return { left: (lo / trackW) * 100, right: 100 - ((lo + MIN_BOX_PX) / trackW) * 100 };
  });
  const rangeText = $derived(shown ? `${formatDateTime(shown.min)} – ${formatDateTime(shown.max)}` : "No data");

  // --- drawing -----------------------------------------------------------------------------------

  function css(name: string): string {
    return getComputedStyle(canvas).getPropertyValue(name).trim();
  }

  function draw() {
    if (!canvas || !track) return;
    const ratio = dpr();
    const w = Math.max(1, Math.round(track.clientWidth * ratio));
    const h = Math.max(1, Math.round(track.clientHeight * ratio));
    if (canvas.width !== w) canvas.width = w;
    if (canvas.height !== h) canvas.height = h;
    const ctx = canvas.getContext("2d");
    if (!ctx) return;
    ctx.clearRect(0, 0, w, h);
    if (!ext) return;

    let lo = Infinity;
    let hi = -Infinity;
    for (const s of samples) {
      const v = s.value?.number;
      if (v == null || !Number.isFinite(v)) continue;
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
    if (lo > hi) return;
    const padY = 3 * ratio;
    const y = (v: number) => (hi === lo ? h / 2 : h - padY - ((v - lo) / (hi - lo)) * (h - 2 * padY));
    const x = (ms: number) => (span > 0 ? ((ms - ext.min) / span) * (w - 1) : w / 2);

    const line = css("--chart-line") || "#0a6c7e";
    ctx.lineWidth = Math.max(1, ratio);
    ctx.strokeStyle = line;
    ctx.fillStyle = line;
    ctx.lineJoin = "round";

    if (samples.length <= w) {
      // Few samples: a line (stepped for Boolean and Integer), like the main chart.
      const stepped = isStepped(valueType);
      ctx.beginPath();
      let pen = false;
      let lastY = 0;
      for (const s of samples) {
        const v = s.value?.number;
        if (v == null || !Number.isFinite(v)) {
          pen = false;
          continue;
        }
        const px = x(s.timeMs);
        const py = y(v);
        if (!pen) ctx.moveTo(px, py);
        else {
          if (stepped) ctx.lineTo(px, lastY);
          ctx.lineTo(px, py);
        }
        pen = true;
        lastY = py;
      }
      ctx.stroke();
      if (samples.length === 1 || span === 0) {
        const v = samples[0].value?.number;
        if (v != null) ctx.fillRect(x(samples[0].timeMs) - ratio, y(v) - ratio, 2 * ratio, 2 * ratio);
      }
      return;
    }

    // Many samples: one min/max column per pixel; each column also reaches the previous value so that the line stays connected.
    const colMin = new Float64Array(w).fill(Infinity);
    const colMax = new Float64Array(w).fill(-Infinity);
    const colLast = new Float64Array(w).fill(NaN);
    for (const s of samples) {
      const v = s.value?.number;
      if (v == null || !Number.isFinite(v)) continue;
      const c = Math.min(w - 1, Math.max(0, Math.round(x(s.timeMs))));
      if (v < colMin[c]) colMin[c] = v;
      if (v > colMax[c]) colMax[c] = v;
      colLast[c] = v;
    }
    let prev = NaN;
    for (let c = 0; c < w; c++) {
      if (colMin[c] === Infinity) continue;
      let a = colMin[c];
      let b = colMax[c];
      if (!Number.isNaN(prev)) {
        if (prev < a) a = prev;
        if (prev > b) b = prev;
      }
      const top = y(b);
      const bottom = y(a);
      ctx.fillRect(c, top, 1, Math.max(1, bottom - top));
      prev = colLast[c];
    }
  }

  function dpr(): number {
    return typeof devicePixelRatio === "number" && devicePixelRatio > 0 ? devicePixelRatio : 1;
  }

  $effect(() => {
    void version;
    void samples;
    void valueType;
    draw();
  });

  // Theme change: the colours are read from CSS variables in draw(). The first run is skipped, the effect above draws.
  let themeSeen = false;
  $effect(() => {
    void theme.resolved;
    if (!themeSeen) {
      themeSeen = true;
      return;
    }
    untrack(draw);
  });

  onMount(() => {
    trackW = track.clientWidth;
    const ro = new ResizeObserver(() => {
      trackW = track.clientWidth;
      draw();
    });
    ro.observe(track);
    return () => {
      ro.disconnect();
    };
  });

  // --- pointer -----------------------------------------------------------------------------------

  type Part = "min" | "max" | "mid";
  let drag: { id: number; part: Part; offset: number; startMs: number; startWin: TimeWindow } | null = null;

  function msFromEvent(e: PointerEvent): number {
    const r = track.getBoundingClientRect();
    return msAt(r.width > 0 ? (e.clientX - r.left) / r.width : 0, ext!.min, ext!.max);
  }

  function onPointerDown(e: PointerEvent) {
    if (!ext || !usable || !e.isPrimary || (e.pointerType === "mouse" && e.button !== 0)) return;
    const ms = msFromEvent(e);
    const target = (e.target as HTMLElement).closest<HTMLElement>("[data-part]");
    let part = target?.dataset.part as Part | undefined;
    let startWin = win;
    if (!part) {
      // A click next to the window centres it there; dragging on goes on moving it.
      if (win === null) return;
      const centre = (win.min + win.max) / 2;
      startWin = panWindow(win, ms - centre, ext.min, ext.max);
      win = startWin;
      part = "mid";
    }
    const cur = resolveWindow(startWin, ext.min, ext.max);
    const offset = part === "min" ? ms - cur.min : part === "max" ? ms - cur.max : 0;
    drag = { id: e.pointerId, part, offset, startMs: ms, startWin };
    track.setPointerCapture(e.pointerId);
    e.preventDefault();
  }

  function onPointerMove(e: PointerEvent) {
    if (!drag || e.pointerId !== drag.id || !ext) return;
    if (e.buttons === 0) {
      // The button was released outside of what we get events for.
      onPointerEnd(e);
      return;
    }
    const ms = msFromEvent(e);
    if (drag.part === "mid") win = panWindow(drag.startWin, ms - drag.startMs, ext.min, ext.max);
    else win = resizeWindow(drag.startWin, drag.part, ms - drag.offset, ext.min, ext.max);
  }

  function onPointerEnd(e: PointerEvent) {
    if (!drag || e.pointerId !== drag.id) return;
    if (track.hasPointerCapture(e.pointerId)) track.releasePointerCapture(e.pointerId);
    drag = null;
  }

  function onLostCapture(e: PointerEvent) {
    if (drag && e.pointerId === drag.id) drag = null;
  }

  function showAll() {
    win = null;
  }

  // --- keyboard ----------------------------------------------------------------------------------

  function stepOf(e: KeyboardEvent): number {
    return (e.shiftKey ? BIG_STEP : STEP) * span;
  }

  function onEdgeKey(edge: "min" | "max", e: KeyboardEvent) {
    if (!ext || !usable || !shown) return;
    const cur = edge === "min" ? shown.min : shown.max;
    let to: number;
    if (e.key === "ArrowLeft" || e.key === "ArrowDown") to = cur - stepOf(e);
    else if (e.key === "ArrowRight" || e.key === "ArrowUp") to = cur + stepOf(e);
    else if (e.key === "Home") to = ext.min;
    else if (e.key === "End") to = ext.max;
    else return;
    e.preventDefault();
    win = resizeWindow(win, edge, to, ext.min, ext.max);
  }

  function onMidKey(e: KeyboardEvent) {
    if (!ext || !usable || win === null) return;
    let delta: number;
    if (e.key === "ArrowLeft" || e.key === "ArrowDown") delta = -stepOf(e);
    else if (e.key === "ArrowRight" || e.key === "ArrowUp") delta = stepOf(e);
    else if (e.key === "Home") delta = ext.min - win.min;
    else if (e.key === "End") delta = ext.max - win.max;
    else return;
    e.preventDefault();
    win = panWindow(win, delta, ext.min, ext.max);
  }

  function onTrackKey(e: KeyboardEvent) {
    if (e.key === "Escape" && win !== null) {
      e.preventDefault();
      showAll();
    }
  }

  const textOf = (ms: number | undefined) => (ms === undefined ? "" : formatDateTime(ms));
</script>

<div class="bar">
  <!-- svelte-ignore a11y_no_noninteractive_element_interactions -->
  <div
    class="track"
    class:idle={!usable}
    bind:this={track}
    role="group"
    aria-label="Time range of the chart. Double-click to show all data."
    onpointerdown={onPointerDown}
    onpointermove={onPointerMove}
    onpointerup={onPointerEnd}
    onpointercancel={onPointerEnd}
    onlostpointercapture={onLostCapture}
    ondblclick={showAll}
    onkeydown={onTrackKey}
  >
    <canvas bind:this={canvas} aria-hidden="true"></canvas>
    {#if usable && ext}
      <div class="win" style:left={`${box.left}%`} style:right={`${box.right}%`}>
        <!-- svelte-ignore a11y_no_noninteractive_tabindex -->
        <div
          class="mid"
          data-part="mid"
          role="group"
          tabindex="0"
          aria-label="Visible range, move with the arrow keys"
          onkeydown={onMidKey}
        ></div>
        <div
          class="handle min"
          data-part="min"
          role="slider"
          tabindex="0"
          aria-label="Start of the visible range"
          aria-orientation="horizontal"
          aria-valuemin={ext.min}
          aria-valuemax={ext.max}
          aria-valuenow={shown?.min}
          aria-valuetext={textOf(shown?.min)}
          onkeydown={(e) => onEdgeKey("min", e)}
        ></div>
        <div
          class="handle max"
          data-part="max"
          role="slider"
          tabindex="0"
          aria-label="End of the visible range"
          aria-orientation="horizontal"
          aria-valuemin={ext.min}
          aria-valuemax={ext.max}
          aria-valuenow={shown?.max}
          aria-valuetext={textOf(shown?.max)}
          onkeydown={(e) => onEdgeKey("max", e)}
        ></div>
      </div>
    {/if}
  </div>
  <div class="label">
    <span class="range mono" aria-live="off">{rangeText}</span>
    <button class="btn ghost small" type="button" disabled={win === null} onclick={showAll} title="Show all data (Esc)">All</button>
  </div>
</div>

<style>
  .bar {
    flex: none;
    padding-top: 6px;
  }
  .track {
    position: relative;
    height: 34px;
    overflow: hidden;
    border: 1px solid var(--line);
    border-radius: var(--radius);
    background: var(--surface-2);
    touch-action: none;
    user-select: none;
    cursor: pointer;
  }
  .track.idle {
    cursor: default;
  }
  canvas {
    position: absolute;
    inset: 0;
    width: 100%;
    height: 100%;
    display: block;
  }
  .win {
    position: absolute;
    top: 0;
    bottom: 0;
    border: 1px solid var(--accent);
    box-sizing: border-box;
    /* Dims everything outside of the window; the track clips it. */
    box-shadow: 0 0 0 100vmax color-mix(in srgb, var(--surface) 62%, transparent);
  }
  .mid {
    position: absolute;
    inset: 0;
    cursor: grab;
  }
  .mid:active {
    cursor: grabbing;
  }
  .handle {
    position: absolute;
    top: 0;
    bottom: 0;
    width: 9px;
    background: var(--accent);
    cursor: ew-resize;
  }
  .handle::after {
    content: "";
    position: absolute;
    top: 50%;
    left: 50%;
    width: 1px;
    height: 12px;
    transform: translate(-50%, -50%);
    background: var(--accent-ink);
    box-shadow: -2px 0 0 var(--accent-ink), 2px 0 0 var(--accent-ink);
    opacity: 0.8;
  }
  .handle.min {
    left: -1px;
    border-radius: 3px 0 0 3px;
  }
  .handle.max {
    right: -1px;
    border-radius: 0 3px 3px 0;
  }
  .mid:focus-visible,
  .handle:focus-visible {
    outline: 2px solid var(--focus);
    outline-offset: -2px;
  }
  .label {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 8px;
    min-height: 26px;
    padding-top: 2px;
    color: var(--ink-2);
    font-size: 12px;
  }
  .range {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .small {
    height: 22px;
    padding: 0 8px;
  }
</style>
