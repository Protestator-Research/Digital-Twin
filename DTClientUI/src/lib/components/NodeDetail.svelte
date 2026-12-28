<script lang="ts">
  import type { TwinSession } from "../stores/twins.svelte";
  import { formatCount, formatDateTime, isoTime, valueTypeLabel } from "../util/format";
  import { descendantCount } from "../util/tree";
  import EmptyState from "./EmptyState.svelte";
  import Icon from "./Icon.svelte";
  import NodeSamples from "./NodeSamples.svelte";

  let { session }: { session: TwinSession } = $props();

  const node = $derived(session.selected);
  const parts = $derived(node ? node.path.split("/") : []);
</script>

<section class="detail" aria-label="Selected node">
  {#if !node}
    <EmptyState icon="variable" title="No node selected">Select a variable or function in the tree to see its values.</EmptyState>
  {:else}
    <header>
      <nav class="path mono" aria-label="Path">
        {#each parts as part, i (i)}
          {#if i > 0}<span class="sep">/</span>{/if}<span class:last={i === parts.length - 1}>{part}</span>
        {/each}
      </nav>
      <dl>
        <div>
          <dt>Kind</dt>
          <dd>
            {#if node.kind === "variable" && node.valueType}
              {valueTypeLabel(node.valueType)} variable
            {:else if node.kind === "function"}
              Function
            {:else}
              Group
            {/if}
          </dd>
        </div>
        {#if node.kind === "variable"}
          <div class="wide">
            <dt>Latest value</dt>
            <dd class="mono big" title={node.latest?.value?.text}>{node.latest?.value?.text ?? "none yet"}</dd>
          </div>
        {/if}
        {#if node.kind !== "group"}
          <div>
            <dt>Last update</dt>
            <dd class="mono" title={node.latest ? isoTime(node.latest.timeMs) : undefined}>
              {node.latest ? formatDateTime(node.latest.timeMs) : "none yet"}
            </dd>
          </div>
          <div>
            <dt>{node.kind === "function" ? "Calls" : "Samples"}</dt>
            <dd class="mono">{formatCount(node.sampleCount)}</dd>
          </div>
        {:else}
          <div>
            <dt>Contains</dt>
            <dd>{formatCount(descendantCount(session.nodes, node.path))} nodes</dd>
          </div>
        {/if}
      </dl>
      {#if node.warning}
        <p class="warning"><Icon name="warning" /> <span>{node.warning}</span></p>
      {/if}
    </header>
    {#if node.kind === "group"}
      <EmptyState icon="group" title="Groups hold no samples">Select a variable or function inside this group.</EmptyState>
    {:else}
      {#key `${session.twinId}\u0000${node.path}`}
        <NodeSamples twinId={session.twinId} twinName={session.name} {node} />
      {/key}
    {/if}
  {/if}
</section>

<style>
  .detail {
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
    min-width: 0;
  }
  header {
    padding: 10px 12px 8px;
    border-bottom: 1px solid var(--line);
  }
  .path {
    display: flex;
    flex-wrap: wrap;
    color: var(--ink-2);
    font-size: 12px;
    word-break: break-all;
  }
  .path .sep {
    margin: 0 4px;
    color: var(--ink-3);
  }
  .path .last {
    color: var(--ink);
    font-weight: 700;
  }
  dl {
    display: flex;
    flex-wrap: wrap;
    gap: 6px 26px;
    margin: 8px 0 0;
  }
  dl div {
    min-width: 0;
  }
  dt {
    font-size: 11.5px;
    color: var(--ink-3);
  }
  dd {
    margin: 0;
  }
  .big {
    font-size: 18px;
    line-height: 1.2;
    max-width: 28ch;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .warning {
    display: flex;
    gap: 6px;
    align-items: flex-start;
    margin: 8px 0 0;
    padding: 5px 8px;
    border-radius: var(--radius);
    background: var(--warn-bg);
    color: var(--warn);
  }
  .warning :global(svg) {
    flex: none;
    margin-top: 2px;
  }
</style>
