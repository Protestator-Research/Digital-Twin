<script lang="ts">
  import { twins } from "../stores/twins.svelte";
  import { safeId } from "../util/ids";
  import Icon from "./Icon.svelte";

  function onKeydown(e: KeyboardEvent) {
    const list = twins.sessions;
    const i = list.findIndex((s) => s.twinId === twins.activeId);
    if (i < 0) return;
    let next = -1;
    if (e.key === "ArrowRight") next = (i + 1) % list.length;
    else if (e.key === "ArrowLeft") next = (i - 1 + list.length) % list.length;
    else if (e.key === "Home") next = 0;
    else if (e.key === "End") next = list.length - 1;
    else if (e.key === "Delete") {
      e.preventDefault();
      const neighbour = list[i + 1] ?? list[i - 1];
      void twins.close(list[i].twinId);
      // the focused tab is removed: go to its neighbour, or to the project tree after the last tab
      queueMicrotask(() => {
        const target = neighbour ? `tab-${safeId(neighbour.twinId)}` : "project-tree";
        document.getElementById(target)?.focus();
      });
      return;
    }
    if (next < 0) return;
    e.preventDefault();
    twins.activate(list[next].twinId);
    queueMicrotask(() => document.getElementById(`tab-${safeId(list[next].twinId)}`)?.focus());
  }
</script>

{#if twins.sessions.length > 0}
  <div class="tabs" role="tablist" aria-label="Opened twins" tabindex="-1" onkeydown={onKeydown}>
    {#each twins.sessions as s (s.twinId)}
      {@const active = s.twinId === twins.activeId}
      <div class="tab" class:active role="presentation">
        <button
          id={`tab-${safeId(s.twinId)}`}
          class="select"
          type="button"
          role="tab"
          aria-selected={active}
          aria-controls={active ? `panel-${safeId(s.twinId)}` : undefined}
          tabindex={active ? 0 : -1}
          onclick={() => twins.activate(s.twinId)}
        >
          <span class="dot {s.state}" title={s.state}></span>
          <span class="name">{s.name}</span>
        </button>
        <button
          class="close"
          type="button"
          tabindex="-1"
          aria-label={`Close ${s.name}`}
          title="Close"
          onclick={() => twins.close(s.twinId)}
        >
          <Icon name="close" size={12} />
        </button>
      </div>
    {/each}
  </div>
{/if}

<style>
  .tabs {
    display: flex;
    align-items: stretch;
    height: 34px;
    background: var(--bg);
    border-bottom: 1px solid var(--line);
    overflow-x: auto;
    padding: 0 6px;
    gap: 2px;
  }
  .tab {
    display: flex;
    align-items: center;
    margin-top: 4px;
    border: 1px solid transparent;
    border-bottom: none;
    border-radius: var(--radius) var(--radius) 0 0;
    color: var(--ink-2);
  }
  .tab:hover {
    background: var(--hover);
  }
  .tab.active {
    background: var(--surface);
    border-color: var(--line);
    color: var(--ink);
    margin-bottom: -1px;
    box-shadow: inset 0 2px 0 var(--accent);
  }
  .select {
    display: flex;
    align-items: center;
    gap: 7px;
    height: 100%;
    padding: 0 4px 0 10px;
    border: none;
    background: none;
    max-width: 220px;
  }
  .name {
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .close {
    display: inline-flex;
    align-items: center;
    justify-content: center;
    width: 20px;
    height: 20px;
    margin-right: 5px;
    border: none;
    border-radius: 3px;
    background: none;
    color: var(--ink-3);
  }
  .close:hover {
    background: var(--hover);
    color: var(--ink);
  }
  .dot {
    width: 7px;
    height: 7px;
    border-radius: 50%;
    background: var(--ink-3);
    flex: none;
  }
  .dot.live {
    background: var(--ok);
  }
  .dot.subscribing,
  .dot.loading {
    background: var(--info);
  }
  .dot.no_data {
    background: var(--warn);
  }
  .dot.failed {
    background: var(--danger);
  }
</style>
