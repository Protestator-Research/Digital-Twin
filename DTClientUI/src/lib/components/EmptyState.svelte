<script lang="ts">
  import type { Snippet } from "svelte";
  import Icon, { type IconName } from "./Icon.svelte";

  let { icon, title, children }: { icon?: IconName; title: string; children?: Snippet } = $props();
</script>

<div class="empty">
  {#if icon}<span class="glyph"><Icon name={icon} size={22} /></span>{/if}
  <p class="title">{title}</p>
  {#if children}<div class="body">{@render children()}</div>{/if}
</div>

<style>
  .empty {
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    gap: 6px;
    height: 100%;
    min-height: 120px;
    padding: 24px;
    text-align: center;
    color: var(--ink-2);
  }
  .glyph {
    color: var(--ink-3);
  }
  .title {
    margin: 0;
    font-weight: 600;
    color: var(--ink);
  }
  .body {
    max-width: 38ch;
    display: flex;
    flex-direction: column;
    align-items: center;
    gap: 10px;
  }
</style>
