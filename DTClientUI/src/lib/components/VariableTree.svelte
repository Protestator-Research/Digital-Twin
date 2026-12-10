<script lang="ts">
  import type { TwinSession } from "../stores/twins.svelte";
  import { formatCount, formatTime, isoTime, valueTypeLabel } from "../util/format";
  import { safeId } from "../util/ids";
  import { treeNavigate } from "../util/tree";
  import EmptyState from "./EmptyState.svelte";
  import Icon from "./Icon.svelte";

  let { session }: { session: TwinSession } = $props();

  let focusedId = $state<string | null>(null);
  let treeEl: HTMLDivElement | undefined = $state();
  const domId = (path: string) => `vt-${safeId(session.twinId)}-${safeId(path)}`;

  const rows = $derived(session.rows);
  const activeId = $derived(
    focusedId !== null && rows.some((r) => r.id === focusedId)
      ? focusedId
      : session.selectedPath !== null && rows.some((r) => r.id === session.selectedPath)
        ? session.selectedPath
        : (rows[0]?.id ?? null),
  );

  function onKeydown(e: KeyboardEvent) {
    if (e.altKey || e.ctrlKey || e.metaKey) return;
    const r = treeNavigate(rows, activeId, e.key);
    if (!r) return;
    e.preventDefault();
    if (r.focus) {
      focusedId = r.focus;
      queueMicrotask(() => document.getElementById(domId(r.focus!))?.scrollIntoView({ block: "nearest" }));
    }
    if (r.toggle) session.setExpanded(r.toggle.id, r.toggle.expand);
    if (r.activate) session.select(r.activate);
  }

  function valueText(row: (typeof rows)[number]): string {
    const n = row.node;
    if (n.kind === "variable") return n.latest?.value?.text ?? "";
    if (n.kind === "function") return n.sampleCount === 1 ? "1 call" : `${formatCount(n.sampleCount)} calls`;
    return "";
  }
</script>

<div class="wrap">
  <div class="header" aria-hidden="true">
    <span>Name</span><span>Value</span><span>Type</span><span>Last update</span>
  </div>
  {#if rows.length === 0}
    <div class="empty">
      {#if session.state === "subscribing" || session.state === "loading"}
        <EmptyState icon="spinner" title="Waiting for the first values">
          Variables appear here as soon as the twin sends them.
        </EmptyState>
      {:else if session.state === "failed"}
        <EmptyState icon="alert" title="No variables">The twin failed before any variable arrived.</EmptyState>
      {:else}
        <EmptyState icon="variable" title="No variables yet">No messages have arrived for this twin.</EmptyState>
      {/if}
    </div>
  {:else}
    <!-- svelte-ignore a11y_no_noninteractive_tabindex -->
    <div
      class="tree"
      role="tree"
      aria-label={`Variables of ${session.name}`}
      tabindex="0"
      bind:this={treeEl}
      aria-activedescendant={activeId ? domId(activeId) : undefined}
      onkeydown={onKeydown}
    >
      {#each rows as row (row.id)}
        {@const n = row.node}
        <!-- svelte-ignore a11y_click_events_have_key_events -->
        <div
          id={domId(row.id)}
          class="row {n.kind}"
          class:focused={row.id === activeId}
          role="treeitem"
          tabindex="-1"
          aria-level={row.level}
          aria-expanded={row.expandable ? row.expanded : undefined}
          aria-selected={session.selectedPath === row.id}
          onmousedown={(e) => {
            // keep the focus on the tree, so that the keyboard keeps working
            e.preventDefault();
            treeEl?.focus();
          }}
          onclick={() => {
            focusedId = row.id;
            session.select(row.id);
          }}
        >
          <span class="cell name" style:padding-left={`${(row.level - 1) * 16}px`}>
            {#if row.expandable}
              <button
                class="twisty"
                class:expanded={row.expanded}
                type="button"
                tabindex="-1"
                aria-label={row.expanded ? "Collapse" : "Expand"}
                onclick={(e) => {
                  e.stopPropagation();
                  focusedId = row.id;
                  session.setExpanded(row.id, !row.expanded);
                }}
              >
                <Icon name="chevron" size={12} />
              </button>
            {:else}
              <span class="twisty"></span>
            {/if}
            <span class="glyph" title={n.kind === "function" ? "Function" : n.kind === "group" ? "Group" : "Variable"}>
              <Icon name={n.kind === "function" ? "function" : n.kind === "group" ? "group" : "variable"} size={13} />
            </span>
            <span class="label">{n.name}</span>
            {#if n.warning}
              <span class="warn" title={n.warning} role="img" aria-label={`Warning: ${n.warning}`}><Icon name="warning" size={13} /></span>
            {/if}
          </span>
          <span class="cell value mono" title={valueText(row)}>{valueText(row)}</span>
          <span class="cell type">
            {#if n.kind === "variable" && n.valueType}{valueTypeLabel(n.valueType)}{:else if n.kind === "function"}Function{/if}
          </span>
          <span class="cell time mono" title={n.latest ? isoTime(n.latest.timeMs) : undefined}>
            {n.latest ? formatTime(n.latest.timeMs) : ""}
          </span>
        </div>
      {/each}
    </div>
  {/if}
</div>

<style>
  .wrap {
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
    --cols: minmax(150px, 1.3fr) minmax(70px, 0.9fr) 66px 92px;
  }
  .header,
  .row {
    display: grid;
    grid-template-columns: var(--cols);
    column-gap: 10px;
    padding: 0 10px;
  }
  .header {
    height: 26px;
    align-items: center;
    font-size: 11.5px;
    font-weight: 600;
    color: var(--ink-2);
    background: var(--surface-2);
    border-bottom: 1px solid var(--line);
  }
  .tree {
    flex: 1;
    min-height: 0;
    overflow: auto;
    outline: none;
  }
  .empty {
    flex: 1;
  }
  .row {
    height: var(--row-h);
    align-items: center;
    border-left: 2px solid transparent;
    padding-left: 8px;
  }
  .row:hover {
    background: var(--hover);
  }
  .row[aria-selected="true"] {
    background: var(--select);
    border-left-color: var(--accent);
  }
  .tree:focus-visible .row.focused {
    outline: 2px solid var(--focus);
    outline-offset: -2px;
  }
  .cell {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .name {
    display: flex;
    align-items: center;
    gap: 4px;
  }
  .label {
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .group .label {
    font-weight: 600;
  }
  .function .label {
    font-style: italic;
    color: var(--accent);
  }
  .glyph {
    display: inline-flex;
    color: var(--ink-3);
  }
  .function .glyph {
    color: var(--accent);
  }
  .twisty {
    display: inline-flex;
    flex: none;
    align-items: center;
    justify-content: center;
    width: 16px;
    height: 16px;
    padding: 0;
    border: none;
    background: none;
    color: var(--ink-3);
    transition: transform 0.12s;
  }
  .twisty.expanded {
    transform: rotate(90deg);
  }
  .warn {
    display: inline-flex;
    color: var(--warn);
  }
  .value {
    text-align: right;
    color: var(--ink);
  }
  .function .value {
    color: var(--ink-2);
  }
  .type {
    color: var(--ink-2);
    font-size: 12px;
  }
  .time {
    color: var(--ink-2);
  }
</style>
