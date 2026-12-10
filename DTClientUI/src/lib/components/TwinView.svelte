<script lang="ts">
  import { prefs } from "../stores/prefs.svelte";
  import type { TwinSession } from "../stores/twins.svelte";
  import { safeId } from "../util/ids";
  import NodeDetail from "./NodeDetail.svelte";
  import TwinBanner from "./TwinBanner.svelte";
  import VariableTree from "./VariableTree.svelte";

  let { session }: { session: TwinSession } = $props();

  let split: HTMLDivElement;
  let dragging = $state(false);

  function clamp(v: number) {
    return Math.min(0.8, Math.max(0.2, v));
  }

  function onPointerDown(e: PointerEvent) {
    dragging = true;
    (e.currentTarget as HTMLElement).setPointerCapture(e.pointerId);
  }
  function onPointerMove(e: PointerEvent) {
    if (!dragging) return;
    const r = split.getBoundingClientRect();
    prefs.treeShare = clamp((e.clientX - r.left) / r.width);
  }
  function onKeydown(e: KeyboardEvent) {
    if (e.key === "ArrowLeft") prefs.treeShare = clamp(prefs.treeShare - 0.03);
    else if (e.key === "ArrowRight") prefs.treeShare = clamp(prefs.treeShare + 0.03);
    else return;
    e.preventDefault();
  }
</script>

<div class="twin" id={`panel-${safeId(session.twinId)}`} role="tabpanel" aria-labelledby={`tab-${safeId(session.twinId)}`}>
  <TwinBanner {session} />
  <div class="split" bind:this={split} style:grid-template-columns={`${prefs.treeShare}fr 6px ${1 - prefs.treeShare}fr`}>
    <div class="pane left"><VariableTree {session} /></div>
    <!-- svelte-ignore a11y_no_noninteractive_tabindex, a11y_no_noninteractive_element_interactions -->
    <div
      class="bar"
      class:dragging
      role="separator"
      aria-orientation="vertical"
      aria-label="Resize panels"
      aria-valuenow={Math.round(prefs.treeShare * 100)}
      aria-valuemin={20}
      aria-valuemax={80}
      tabindex="0"
      onpointerdown={onPointerDown}
      onpointermove={onPointerMove}
      onpointerup={() => (dragging = false)}
      onpointercancel={() => (dragging = false)}
      onlostpointercapture={() => (dragging = false)}
      onkeydown={onKeydown}
    ></div>
    <div class="pane right"><NodeDetail {session} /></div>
  </div>
</div>

<style>
  .twin {
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
    background: var(--surface);
  }
  .split {
    flex: 1;
    min-height: 0;
    display: grid;
  }
  .pane {
    min-width: 0;
    min-height: 0;
    overflow: hidden;
  }
  .bar {
    cursor: col-resize;
    background: var(--line);
    touch-action: none;
  }
  .bar:hover,
  .bar.dragging {
    background: var(--accent);
  }
</style>
