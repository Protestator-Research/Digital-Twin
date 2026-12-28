<script lang="ts">
  import { onMount, tick } from "svelte";
  import type { SampleFeed } from "../stores/sampleFeed.svelte";
  import { formatCount, formatDateTime, isoTime } from "../util/format";
  import { isAtBottom, parameterNames, parameterText, visibleWindow } from "../util/samples";

  /** "value" = time and value; "calls" = time and one column per parameter. */
  let { feed, mode }: { feed: SampleFeed; mode: "value" | "calls" } = $props();

  const ROW_H = 24;

  // bind:this sets this to null when the table is unmounted
  let scroller: HTMLDivElement | null | undefined = $state();
  let scrollTop = $state(0);
  let viewport = $state(300);
  let following = $state(true);
  let droppedSeen = 0;

  const names = $derived.by(() => {
    void feed.version;
    return mode === "calls" ? parameterNames(feed.samples) : [];
  });
  const total = $derived.by(() => {
    void feed.version;
    return feed.samples.length;
  });
  const win = $derived(visibleWindow(scrollTop, viewport, ROW_H, total));
  const slice = $derived.by(() => {
    void feed.version;
    return feed.samples.slice(win.start, win.end);
  });
  const cols = $derived(
    mode === "calls" ? `64px 190px repeat(${Math.max(1, names.length)}, minmax(90px, 1fr))` : "64px 190px minmax(120px, 1fr)",
  );

  function onScroll() {
    if (!scroller) return;
    scrollTop = scroller.scrollTop;
    following = isAtBottom(scroller.scrollTop, scroller.clientHeight, scroller.scrollHeight);
  }

  function jumpToNewest() {
    if (!scroller) return;
    following = true;
    scroller.scrollTop = scroller.scrollHeight;
  }

  $effect(() => {
    void feed.version;
    // At the cap, new samples push rows out at the front. Keep what the user looks at in place.
    const dropped = feed.droppedTotal - droppedSeen;
    droppedSeen = feed.droppedTotal;
    if (!following && dropped > 0 && scroller) {
      scroller.scrollTop = Math.max(0, scroller.scrollTop - dropped * ROW_H);
      scrollTop = scroller.scrollTop;
    }
  });

  $effect(() => {
    void total;
    void feed.version;
    if (following) {
      // wait for the spacer to grow before scrolling to the end
      void tick().then(() => {
        if (following && scroller) {
          scroller.scrollTop = scroller.scrollHeight;
          scrollTop = scroller.scrollTop;
        }
      });
    }
  });

  onMount(() => {
    const el = scroller;
    if (!el) return;
    viewport = el.clientHeight;
    const ro = new ResizeObserver(() => {
      viewport = el.clientHeight;
    });
    ro.observe(el);
    return () => ro.disconnect();
  });
</script>

<div class="table" role="table" aria-label="Samples" aria-rowcount={total + 1}>
  <div class="head" role="row" style:grid-template-columns={cols}>
    <span class="c num" role="columnheader">Seq</span>
    <span class="c" role="columnheader">Time</span>
    {#if mode === "calls"}
      {#each names as n (n)}<span class="c" role="columnheader">{n}</span>{/each}
      {#if names.length === 0}<span class="c" role="columnheader">Parameters</span>{/if}
    {:else}
      <span class="c" role="columnheader">Value</span>
    {/if}
  </div>
  <!-- svelte-ignore a11y_no_noninteractive_tabindex -->
  <div class="scroller" bind:this={scroller} onscroll={onScroll} role="rowgroup" tabindex="0" aria-label="Sample rows">
    <div class="space" style:height={`${total * ROW_H}px`}>
      <div class="window" style:transform={`translateY(${win.start * ROW_H}px)`}>
        {#each slice as s, i (s.seq)}
          <div class="row" role="row" aria-rowindex={win.start + i + 2} style:grid-template-columns={cols}>
            <span class="c num mono" role="cell">{s.seq}</span>
            <span class="c mono" role="cell" title={isoTime(s.timeMs)}>{formatDateTime(s.timeMs)}</span>
            {#if mode === "calls"}
              {#each names as n (n)}<span class="c mono" role="cell">{parameterText(s, n)}</span>{/each}
            {:else}
              <span class="c mono" role="cell">{s.value?.text ?? ""}</span>
            {/if}
          </div>
        {/each}
      </div>
    </div>
  </div>
  <div class="foot">
    <span>{formatCount(total)} {total === 1 ? "row" : "rows"}</span>
    {#if following}
      <span class="live">Following newest</span>
    {:else}
      <button class="btn ghost" type="button" onclick={jumpToNewest}>Jump to newest</button>
    {/if}
  </div>
</div>

<style>
  .table {
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
  }
  .head,
  .row {
    display: grid;
    column-gap: 10px;
    padding: 0 10px;
    align-items: center;
  }
  .head {
    height: 26px;
    font-size: 11.5px;
    font-weight: 600;
    color: var(--ink-2);
    background: var(--surface-2);
    border-bottom: 1px solid var(--line);
  }
  .scroller {
    flex: 1;
    min-height: 0;
    overflow: auto;
    /* scrollTop is compensated by hand when rows are dropped at the front */
    overflow-anchor: none;
    outline-offset: -2px;
  }
  .space {
    position: relative;
  }
  .window {
    position: absolute;
    inset: 0 0 auto 0;
  }
  .row {
    height: 24px;
    border-bottom: 1px solid var(--line);
  }
  .row:hover {
    background: var(--hover);
  }
  .c {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .num {
    text-align: right;
    color: var(--ink-3);
  }
  .foot {
    display: flex;
    justify-content: space-between;
    align-items: center;
    height: 28px;
    padding: 0 10px;
    border-top: 1px solid var(--line);
    color: var(--ink-2);
    font-size: 12px;
  }
  .live {
    color: var(--ok);
  }
  .foot .btn {
    height: 22px;
    padding: 0 6px;
  }
</style>
