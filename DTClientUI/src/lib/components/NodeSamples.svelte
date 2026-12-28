<script lang="ts">
  import { onDestroy } from "svelte";
  import type { NodeInfo } from "../api/types";
  import { prefs, type DetailView } from "../stores/prefs.svelte";
  import { SampleFeed } from "../stores/sampleFeed.svelte";
  import { errorText } from "../util/errors";
  import { isChartable } from "../util/samples";
  import EmptyState from "./EmptyState.svelte";
  import Icon from "./Icon.svelte";
  import SampleChart from "./SampleChart.svelte";
  import SampleTable from "./SampleTable.svelte";

  let { twinId, twinName, node }: { twinId: string; twinName: string; node: NodeInfo } = $props();

  // The parent re-creates this component for another node, so twinId and path are fixed here.
  // svelte-ignore state_referenced_locally
  const feed = new SampleFeed(twinId, node.path);
  onDestroy(() => feed.dispose());

  $effect(() => {
    feed.notify(node.sampleCount);
  });

  const chartable = $derived(isChartable(node));
  const view = $derived<DetailView>(chartable ? prefs.detailView : "table");
  const empty = $derived.by(() => {
    void feed.version;
    return feed.samples.length === 0;
  });

  function pick(v: DetailView) {
    prefs.detailView = v;
  }

  function onKeydown(e: KeyboardEvent) {
    if (!chartable) return;
    if (e.key === "ArrowLeft" || e.key === "ArrowRight" || e.key === "Home" || e.key === "End") {
      e.preventDefault();
      const next: DetailView = e.key === "ArrowLeft" || e.key === "Home" ? "chart" : "table";
      pick(next);
      queueMicrotask(() => document.getElementById(`view-${next}`)?.focus());
    }
  }
</script>

<div class="samples">
  <div class="switch" role="tablist" aria-label="Sample view" tabindex="-1" onkeydown={onKeydown}>
    <button
      id="view-chart"
      type="button"
      role="tab"
      aria-selected={view === "chart"}
      aria-controls="samples-body"
      tabindex={view === "chart" ? 0 : -1}
      disabled={!chartable}
      title={chartable ? "Show as chart" : "Only numeric variables can be charted"}
      onclick={() => pick("chart")}
    >
      <Icon name="chart" /> Chart
    </button>
    <button
      id="view-table"
      type="button"
      role="tab"
      aria-selected={view === "table"}
      aria-controls="samples-body"
      tabindex={view === "table" ? 0 : -1}
      onclick={() => pick("table")}
    >
      <Icon name="table" /> {node.kind === "function" ? "Calls" : "Table"}
    </button>
    {#if !chartable && node.kind === "variable"}
      <span class="hint">Chart is available for numeric variables.</span>
    {/if}
  </div>
  {#if feed.error}
    <div class="fail" role="alert">
      <Icon name="alert" />
      <span class="msg">Could not load samples. {errorText(feed.error)}</span>
      <button class="btn" type="button" onclick={() => feed.retry()}>Retry</button>
    </div>
  {/if}
  <div class="body" id="samples-body" role="tabpanel" aria-labelledby={`view-${view}`}>
    {#if feed.loading && empty}
      <EmptyState icon="spinner" title="Loading samples" />
    {:else if empty && feed.error}
      <EmptyState icon="alert" title="Samples not loaded" />
    {:else if empty}
      <EmptyState icon="table" title="No samples yet">
        {node.kind === "function" ? "This function has not been called since the twin was opened." : "No value has arrived for this variable yet."}
      </EmptyState>
    {:else if view === "chart"}
      <SampleChart {feed} valueType={node.valueType} label={node.name} {twinName} path={node.path} />
    {:else}
      <SampleTable {feed} mode={node.kind === "function" ? "calls" : "value"} />
    {/if}
  </div>
</div>

<style>
  .samples {
    display: flex;
    flex-direction: column;
    flex: 1;
    min-height: 0;
  }
  .switch {
    display: flex;
    align-items: center;
    gap: 2px;
    padding: 6px 10px 0;
    border-bottom: 1px solid var(--line);
  }
  .switch button {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    height: 28px;
    padding: 0 10px;
    border: none;
    border-bottom: 2px solid transparent;
    background: none;
    color: var(--ink-2);
  }
  .switch button:hover:not(:disabled) {
    color: var(--ink);
  }
  .switch button[aria-selected="true"] {
    color: var(--ink);
    font-weight: 600;
    border-bottom-color: var(--accent);
  }
  .switch button:disabled {
    opacity: 0.4;
    cursor: default;
  }
  .hint {
    margin-left: 8px;
    color: var(--ink-3);
    font-size: 12px;
  }
  .fail {
    display: flex;
    align-items: center;
    gap: 8px;
    padding: 6px 10px;
    background: var(--danger-bg);
    color: var(--danger);
    border-bottom: 1px solid var(--line);
  }
  .fail .msg {
    flex: 1;
    min-width: 0;
    color: var(--ink);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .body {
    flex: 1;
    min-height: 0;
  }
</style>
