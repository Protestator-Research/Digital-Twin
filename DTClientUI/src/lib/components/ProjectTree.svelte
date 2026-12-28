<script lang="ts">
  import type { TwinInfo } from "../api/types";
  import { app } from "../stores/app.svelte";
  import { twins } from "../stores/twins.svelte";
  import { safeId } from "../util/ids";
  import { treeNavigate, type NavRow } from "../util/tree";
  import EmptyState from "./EmptyState.svelte";
  import Icon from "./Icon.svelte";

  interface Row extends NavRow {
    kind: "project" | "twin";
    label: string;
    level: number;
    twin?: TwinInfo;
    note?: string | null;
    noteKind?: "error" | "problem";
    description?: string | null;
  }

  let collapsed = $state.raw<Set<string>>(new Set());
  let focusedId = $state<string | null>(null);
  let treeEl: HTMLDivElement | undefined = $state();

  const rows = $derived.by<Row[]>(() => {
    const out: Row[] = [];
    // Keys must be unique even if the server sends a duplicate id.
    const seen = new Map<string, number>();
    const uid = (base: string) => {
      const n = seen.get(base) ?? 0;
      seen.set(base, n + 1);
      return n === 0 ? base : `${base}#${n}`;
    };
    for (const p of app.projects) {
      const id = uid(`p:${p.id}`);
      const expandable = p.twins.length > 0;
      const expanded = expandable && !collapsed.has(id);
      out.push({
        id,
        kind: "project",
        label: p.name,
        level: 1,
        expandable,
        expanded,
        parentId: null,
        note: p.twinsError,
        noteKind: "error",
        description: p.description,
      });
      if (expanded) {
        for (const t of p.twins) {
          out.push({
            id: uid(`t:${t.id}`),
            kind: "twin",
            label: t.name,
            level: 2,
            expandable: false,
            expanded: false,
            parentId: id,
            twin: t,
            note: t.problem,
            noteKind: "problem",
          });
        }
      }
    }
    return out;
  });

  const activeId = $derived(focusedId !== null && rows.some((r) => r.id === focusedId) ? focusedId : (rows[0]?.id ?? null));

  function toggle(id: string, expand: boolean) {
    const next = new Set(collapsed);
    if (expand) next.delete(id);
    else next.add(id);
    collapsed = next;
  }

  function activate(row: Row) {
    focusedId = row.id;
    if (row.kind === "twin" && row.twin) void twins.open(row.twin);
    else if (row.expandable) toggle(row.id, !row.expanded);
  }

  function onKeydown(e: KeyboardEvent) {
    if (e.altKey || e.ctrlKey || e.metaKey) return;
    const r = treeNavigate(rows, activeId, e.key);
    if (!r) return;
    e.preventDefault();
    if (r.focus) {
      focusedId = r.focus;
      queueMicrotask(() => document.getElementById(`pt-${safeId(r.focus!)}`)?.scrollIntoView({ block: "nearest" }));
    }
    if (r.toggle) toggle(r.toggle.id, r.toggle.expand);
    if (r.activate) {
      const row = rows.find((x) => x.id === r.activate);
      if (row) activate(row);
    }
  }
</script>

<div class="head">
  <h2>Projects</h2>
  <button
    class="btn icon ghost"
    type="button"
    title="Refresh projects"
    aria-label="Refresh projects"
    disabled={!app.linked || app.projectsState === "loading"}
    onclick={() => app.refreshProjects()}
  >
    <Icon name={app.projectsState === "loading" ? "spinner" : "refresh"} />
  </button>
</div>

<div class="body">
  {#if rows.length > 0}
    <!-- svelte-ignore a11y_no_noninteractive_tabindex -->
    <div
      id="project-tree"
      class="tree"
      role="tree"
      aria-label="Projects and digital twins"
      tabindex="0"
      bind:this={treeEl}
      aria-activedescendant={activeId ? `pt-${safeId(activeId)}` : undefined}
      onkeydown={onKeydown}
    >
      {#each rows as row (row.id)}
        <!-- svelte-ignore a11y_click_events_have_key_events -->
        <div
          id={`pt-${safeId(row.id)}`}
          class="row"
          class:focused={row.id === activeId}
          class:project={row.kind === "project"}
          class:problem={row.kind === "twin" && !!row.note}
          class:open={row.twin ? twins.isOpen(row.twin.id) : false}
          role="treeitem"
          tabindex="-1"
          aria-level={row.level}
          aria-expanded={row.expandable ? row.expanded : undefined}
          aria-selected={row.twin ? twins.activeId === row.twin.id : false}
          aria-disabled={row.kind === "twin" && !!row.note ? true : undefined}
          style:padding-left={`${6 + (row.level - 1) * 16}px`}
          title={row.note ?? row.description ?? undefined}
          onmousedown={(e) => {
            // keep the focus on the tree, so that the keyboard keeps working
            e.preventDefault();
            treeEl?.focus();
          }}
          onclick={() => activate(row)}
        >
          <span class="line">
            {#if row.expandable}
              <span class="twisty" class:expanded={row.expanded}><Icon name="chevron" size={12} /></span>
            {:else}
              <span class="twisty"></span>
            {/if}
            <span class="glyph"><Icon name={row.kind === "project" ? "project" : "twin"} /></span>
            <span class="label">{row.label}</span>
            {#if row.twin && twins.opening.has(row.twin.id)}
              <span class="status"><Icon name="spinner" size={12} /></span>
            {:else if row.twin && twins.isOpen(row.twin.id)}
              <span class="status dot" title="Open in a tab"></span>
            {/if}
          </span>
          {#if row.note}
            <span class="note" class:err={row.noteKind === "error"}>
              <Icon name={row.noteKind === "error" ? "alert" : "warning"} size={12} />
              <span>{row.noteKind === "problem" ? `Cannot be opened. ${row.note}` : `Twins not loaded. ${row.note}`}</span>
            </span>
          {/if}
        </div>
      {/each}
    </div>
  {:else if app.projectsState === "loading"}
    <EmptyState icon="spinner" title="Loading projects" />
  {:else if app.projectsState === "loaded"}
    <EmptyState icon="project" title="No projects">
      The server returned no projects. Create one in the SysML v2 server, then refresh.
    </EmptyState>
  {:else if app.linked}
    <EmptyState icon="spinner" title="Connecting" />
  {:else}
    <EmptyState icon="plug" title="Not connected yet">
      Connect to the SysML v2 server to see your projects and their digital twins.
      <button class="btn primary" type="button" onclick={() => app.connect()} disabled={app.busy}>Connect</button>
    </EmptyState>
  {/if}
</div>

<style>
  .head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    height: 34px;
    padding: 0 6px 0 12px;
    border-bottom: 1px solid var(--line);
  }
  h2 {
    margin: 0;
    font-size: 12px;
    font-weight: 650;
    color: var(--ink-2);
  }
  .body {
    flex: 1;
    min-height: 0;
    overflow: auto;
  }
  .tree {
    padding: 4px 0;
    min-height: 100%;
    outline: none;
  }
  .row {
    display: flex;
    flex-direction: column;
    padding: 2px 8px 2px 6px;
    cursor: default;
    border-left: 2px solid transparent;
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
  .line {
    display: flex;
    align-items: center;
    gap: 4px;
    min-height: 22px;
  }
  .twisty {
    display: inline-flex;
    width: 14px;
    justify-content: center;
    color: var(--ink-3);
    transition: transform 0.12s;
  }
  .twisty.expanded {
    transform: rotate(90deg);
  }
  .glyph {
    display: inline-flex;
    color: var(--ink-3);
  }
  .project .label {
    font-weight: 600;
  }
  .label {
    flex: 1;
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .row.problem .label,
  .row.problem .glyph {
    color: var(--ink-3);
  }
  .status {
    display: inline-flex;
    color: var(--ink-3);
  }
  .dot {
    width: 7px;
    height: 7px;
    border-radius: 50%;
    background: var(--accent);
  }
  .note {
    display: flex;
    gap: 5px;
    margin: 1px 0 3px 36px;
    font-size: 11.5px;
    line-height: 1.3;
    color: var(--warn);
  }
  .note.err {
    color: var(--danger);
  }
  .note :global(svg) {
    flex: none;
    margin-top: 1px;
  }
</style>
