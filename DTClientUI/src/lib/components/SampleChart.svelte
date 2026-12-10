<script lang="ts">
  import uPlot from "uplot";
  import "uplot/dist/uPlot.min.css";
  import { onMount, untrack } from "svelte";
  import { getBackend } from "../api";
  import type { ExportKind, SampleDto, ValueType } from "../api/types";
  import { notices } from "../stores/notices.svelte";
  import { theme } from "../stores/theme.svelte";
  import type { SampleFeed } from "../stores/sampleFeed.svelte";
  import { composePng, exportFileName, samplesToCsv } from "../util/export";
  import { formatAxisNumber, formatDateTime, formatTimeTicks } from "../util/format";
  import { buildSeries, isStepped, sortedByTime } from "../util/samples";
  import {
    clampWindow,
    dataExtent,
    followWindow,
    resolveWindow,
    sliceByTime,
    zoomAround,
    type TimeWindow,
  } from "../util/timeRange";
  import Icon from "./Icon.svelte";
  import TimeRangeBar from "./TimeRangeBar.svelte";

  let {
    feed,
    valueType,
    label,
    twinName,
    path,
  }: { feed: SampleFeed; valueType: ValueType | null; label: string; twinName: string; path: string } = $props();

  /** Wheel zoom: factor per 100 px of deltaY. */
  const WHEEL_ZOOM = Math.exp(0.15);

  let host: HTMLDivElement;
  let plot: uPlot | null = null;
  let readout = $state("");
  /** Visible time range; null shows everything. Survives a rebuild of the chart. */
  let win = $state<TimeWindow>(null);
  /** The shown samples for the overview bar (same array as `shown`). */
  let barSamples = $state.raw<readonly SampleDto[]>([]);
  /** Newest time of the data the window was last adapted to. */
  let lastMax: number | null = null;
  /** The samples as shown (time-sorted); the cursor index refers to them. */
  let shown: readonly SampleDto[] = [];
  let createdFor: ValueType | null | undefined;

  function css(name: string): string {
    return getComputedStyle(host).getPropertyValue(name).trim();
  }

  function data(): [number[], (number | null)[]] {
    shown = sortedByTime(feed.samples);
    barSamples = shown;
    return buildSeries(shown);
  }

  /** The x range in seconds: the window, or all data. */
  function xRange(): [number, number] | null {
    const ext = dataExtent(shown);
    if (!ext) return null;
    const r = resolveWindow(win, ext.min, ext.max);
    // One sample (or several at the same time) has no width: show a second around it.
    return r.max > r.min ? [r.min / 1000, r.max / 1000] : [r.min / 1000 - 0.5, r.max / 1000 + 0.5];
  }

  /** The x scale is set explicitly; the y scale follows the visible part by itself. */
  function applyScale() {
    const r = xRange();
    if (plot && r) plot.setScale("x", { min: r[0], max: r[1] });
  }

  function onDblClick() {
    win = null;
  }

  function create() {
    if (plot) plot.over.removeEventListener("dblclick", onDblClick);
    plot?.destroy();
    createdFor = valueType;
    const axis = css("--chart-axis");
    const grid = css("--chart-grid");
    const font = `11px ${css("--font-mono") || "monospace"}`;
    const isBool = valueType === "boolean";
    const stepped = isStepped(valueType) ? uPlot.paths.stepped?.({ align: 1 }) : undefined;

    plot = new uPlot(
      {
        width: Math.max(100, host.clientWidth),
        height: Math.max(80, host.clientHeight),
        legend: { show: false },
        // Dragging selects a time range for `win`; uPlot must not zoom by itself.
        cursor: { drag: { x: true, y: false, setScale: false, dist: 4 }, points: { size: 7 } },
        scales: {
          x: { time: true, auto: false, range: (_u, dMin, dMax) => xRange() ?? [dMin, dMax] },
          y: isBool ? { range: [-0.15, 1.15] } : { range: (_u, min, max) => padRange(min, max) },
        },
        axes: [
          {
            stroke: axis,
            font,
            grid: { stroke: grid, width: 1 },
            ticks: { stroke: grid, width: 1 },
            size: 36,
            values: (_u: uPlot, splits: number[]) => formatTimeTicks(splits, splits.length > 1 ? splits[splits.length - 1] - splits[0] : 0),
          },
          {
            stroke: axis,
            font,
            size: isBool ? 52 : 64,
            grid: { stroke: grid, width: 1 },
            ticks: { stroke: grid, width: 1 },
            ...(isBool
              ? { incrs: [1], values: (_u: uPlot, vals: number[]) => vals.map((v) => (v === 0 ? "false" : v === 1 ? "true" : "")) }
              : { values: (_u: uPlot, vals: number[]) => vals.map(formatAxisNumber) }),
          },
        ],
        series: [
          {},
          {
            label,
            stroke: css("--chart-line"),
            fill: css("--chart-fill"),
            width: 1.5,
            paths: stepped,
            spanGaps: false,
            points: { show: (_u, _si, i0, i1) => i1 - i0 < 60, size: 4, fill: css("--chart-line") },
          },
        ],
        hooks: {
          setSelect: [
            (u) => {
              const { left, width } = u.select;
              if (width <= 0) return;
              const a = u.posToVal(left, "x") * 1000;
              const b = u.posToVal(left + width, "x") * 1000;
              u.setSelect({ left: 0, top: 0, width: 0, height: 0 }, false);
              const ext = dataExtent(shown);
              if (ext) win = clampWindow({ min: a, max: b }, ext.min, ext.max);
            },
          ],
          setCursor: [
            (u) => {
              const i = u.cursor.idx;
              const s = i != null ? shown[i] : undefined;
              readout = s ? `${formatDateTime(s.timeMs)}   ${s.value?.text ?? ""}` : "";
            },
          ],
        },
      },
      data(),
      host,
    );
    lastMax = dataExtent(shown)?.max ?? null;
    plot.over.addEventListener("wheel", onWheel, { passive: false });
    plot.over.addEventListener("dblclick", onDblClick);
    applyScale();
  }

  function onWheel(e: WheelEvent) {
    const ext = dataExtent(shown);
    if (!plot || !ext) return;
    e.preventDefault();
    const dy = e.deltaMode === 1 ? e.deltaY * 16 : e.deltaMode === 2 ? e.deltaY * 100 : e.deltaY;
    if (dy === 0) return;
    const anchor = plot.posToVal(e.clientX - plot.over.getBoundingClientRect().left, "x") * 1000;
    win = zoomAround(win, anchor, Math.pow(WHEEL_ZOOM, dy / 100), ext.min, ext.max);
  }

  function padRange(min: number | null, max: number | null): [number, number] {
    if (min === null || max === null) return [0, 1];
    if (min === max) {
      const d = Math.abs(min) * 0.05 || 1;
      return [min - d, max + d];
    }
    const pad = (max - min) * 0.08;
    return [min - pad, max + pad];
  }

  onMount(() => {
    create();
    const ro = new ResizeObserver(() => {
      if (plot && host.clientWidth > 0 && host.clientHeight > 0) {
        plot.setSize({ width: host.clientWidth, height: host.clientHeight });
      }
    });
    ro.observe(host);
    return () => {
      ro.disconnect();
      if (plot) plot.over.removeEventListener("dblclick", onDblClick);
      plot?.destroy();
      plot = null;
    };
  });

  // Theme change: the colours are read from CSS variables when the chart is created, so build it again.
  // The first run is skipped, onMount has just created the chart.
  let themeSeen = false;
  $effect(() => {
    void theme.resolved;
    if (!themeSeen) {
      themeSeen = true;
      return;
    }
    untrack(create);
  });

  // New data: a window at the right edge follows the newest value, then data and x scale are set.
  $effect(() => {
    void feed.version;
    untrack(() => {
      if (!plot) return;
      const d = data();
      const ext = dataExtent(shown);
      if (ext) {
        const next = followWindow(win, lastMax, ext.min, ext.max);
        if (next?.min !== win?.min || next?.max !== win?.max) win = next;
        lastMax = ext.max;
      }
      plot.setData(d, false);
      applyScale();
    });
  });

  // A new window (bar, wheel, selection) only needs a new x scale.
  $effect(() => {
    void win;
    untrack(applyScale);
  });

  // A type change (Integer widening to Real, ...) changes the line style and the axis: build a new chart.
  $effect(() => {
    const vt = valueType;
    untrack(() => {
      if (plot && vt !== createdFor) create();
    });
  });

  // --- export ------------------------------------------------------------------------------------

  let menuOpen = $state(false);
  let menuEl = $state<HTMLDivElement | null>(null);
  let menuButton = $state<HTMLButtonElement | null>(null);

  function openMenu() {
    menuOpen = true;
    queueMicrotask(() => menuEl?.querySelector<HTMLElement>("[role=menuitem]")?.focus());
  }

  function closeMenu(refocus = false) {
    menuOpen = false;
    if (refocus) menuButton?.focus();
  }

  function onMenuKey(e: KeyboardEvent) {
    if (e.key === "Escape") {
      e.preventDefault();
      e.stopPropagation();
      closeMenu(true);
      return;
    }
    const items = [...(menuEl?.querySelectorAll<HTMLElement>("[role=menuitem]") ?? [])];
    const at = items.indexOf(document.activeElement as HTMLElement);
    let next = -1;
    if (e.key === "ArrowDown") next = (at + 1) % items.length;
    else if (e.key === "ArrowUp") next = (at - 1 + items.length) % items.length;
    else if (e.key === "Home") next = 0;
    else if (e.key === "End") next = items.length - 1;
    else if (e.key === "Tab") closeMenu();
    if (next >= 0) {
      e.preventDefault();
      items[next].focus();
    }
  }

  $effect(() => {
    if (!menuOpen) return;
    const onDown = (e: PointerEvent) => {
      const t = e.target as Node;
      if (!menuEl?.contains(t) && !menuButton?.contains(t)) closeMenu();
    };
    window.addEventListener("pointerdown", onDown, true);
    return () => window.removeEventListener("pointerdown", onDown, true);
  });

  function visibleRangeText(): string {
    const ext = dataExtent(shown);
    if (!ext) return "";
    const r = resolveWindow(win, ext.min, ext.max);
    return `${formatDateTime(r.min)} \u2013 ${formatDateTime(r.max)}`;
  }

  async function runExport(kind: ExportKind) {
    closeMenu(true);
    if (!plot) return;
    try {
      const name = exportFileName(twinName, path, kind);
      let bytes: Uint8Array;
      if (kind === "png") {
        bytes = await composePng(plot.ctx.canvas, {
          title: label,
          subtitle: `${twinName}   ${visibleRangeText()}`,
          background: css("--surface") || "#ffffff",
          ink: css("--ink") || "#000000",
          inkMuted: css("--ink-2") || "#555555",
          font: css("--font-ui") || "sans-serif",
          scale: window.devicePixelRatio || 1,
        });
      } else {
        const { start, end } = sliceByTime(shown, win);
        bytes = new TextEncoder().encode(samplesToCsv(shown.slice(start, end), label));
      }
      const saved = await getBackend().saveExport(name, kind, bytes);
      if (saved !== null) {
        const id = notices.info("Export saved", `Saved to ${saved}`);
        setTimeout(() => notices.dismiss(id), 8000);
      }
    } catch (e) {
      notices.push(e);
    }
  }
</script>

<div class="chart">
  <div class="head">
    <div class="readout mono" aria-hidden="true">{readout || " "}</div>
    <div class="export">
      <button
        class="btn ghost"
        type="button"
        bind:this={menuButton}
        aria-haspopup="menu"
        aria-expanded={menuOpen}
        onclick={() => (menuOpen ? closeMenu() : openMenu())}
        onkeydown={(e) => {
          if (e.key === "ArrowDown" && !menuOpen) {
            e.preventDefault();
            openMenu();
          }
        }}
      >
        <Icon name="download" /> Export
      </button>
      {#if menuOpen}
        <div class="menu" role="menu" aria-label="Export" tabindex="-1" bind:this={menuEl} onkeydown={onMenuKey}>
          <button type="button" role="menuitem" tabindex="-1" onclick={() => runExport("png")}>Image (PNG)</button>
          <button type="button" role="menuitem" tabindex="-1" onclick={() => runExport("csv")}>Data (CSV)</button>
        </div>
      {/if}
    </div>
  </div>
  <div class="host" bind:this={host} role="img" aria-label={`Chart of ${label}`}></div>
  <TimeRangeBar samples={barSamples} version={feed.version} bind:window={win} {valueType} />
</div>

<style>
  .chart {
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
    padding: 6px 10px 8px;
  }
  .head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 8px;
    height: 28px;
    flex: none;
  }
  .readout {
    min-width: 0;
    overflow: hidden;
    color: var(--ink-2);
    white-space: pre;
  }
  .export {
    position: relative;
    flex: none;
  }
  .menu {
    position: absolute;
    right: 0;
    top: calc(100% + 2px);
    z-index: 10;
    display: flex;
    flex-direction: column;
    min-width: 150px;
    padding: 4px;
    border: 1px solid var(--line-strong);
    border-radius: var(--radius);
    background: var(--surface);
    box-shadow: var(--shadow);
  }
  .menu button {
    height: 28px;
    padding: 0 10px;
    border: none;
    border-radius: 3px;
    background: none;
    text-align: left;
  }
  .menu button:hover,
  .menu button:focus-visible {
    background: var(--hover);
  }
  .host {
    flex: 1;
    min-height: 0;
    min-width: 0;
    overflow: hidden;
  }
  .host :global(.u-wrap) {
    max-width: 100%;
  }
</style>
