<script lang="ts">
  import { notices } from "../stores/notices.svelte";
  import Icon from "./Icon.svelte";
</script>

{#if notices.items.length > 0}
  <div class="notices" role="region" aria-label="Messages">
    {#each notices.items as n (n.id)}
      <div class="notice" class:info={n.level === "info"} role={n.level === "info" ? "status" : "alert"}>
        <span class="icon"><Icon name={n.level === "info" ? "info" : "alert"} size={16} /></span>
        <div class="text">
          <p class="title">{n.title}</p>
          {#if n.detail}<p class="detail">{n.detail}</p>{/if}
          {#if n.hint}<p class="hint">{n.hint}</p>{/if}
        </div>
        <button class="btn icon ghost" type="button" aria-label="Dismiss message" onclick={() => notices.dismiss(n.id)}>
          <Icon name="close" />
        </button>
      </div>
    {/each}
  </div>
{/if}

<style>
  .notices {
    position: fixed;
    right: 14px;
    bottom: 38px;
    z-index: 20;
    display: flex;
    flex-direction: column;
    gap: 8px;
    width: min(420px, calc(100vw - 28px));
  }
  .notice {
    display: flex;
    gap: 10px;
    align-items: flex-start;
    padding: 10px 6px 10px 12px;
    background: var(--surface);
    border: 1px solid var(--danger);
    border-left-width: 4px;
    border-radius: var(--radius);
    box-shadow: var(--shadow);
  }
  .notice.info {
    border-color: var(--info);
  }
  .notice.info .icon {
    color: var(--info);
  }
  .icon {
    color: var(--danger);
    margin-top: 1px;
  }
  .text {
    flex: 1;
    min-width: 0;
  }
  p {
    margin: 0;
  }
  .title {
    font-weight: 650;
  }
  .detail {
    margin-top: 2px;
    overflow-wrap: anywhere;
  }
  .hint {
    margin-top: 2px;
    color: var(--ink-2);
    font-size: 12px;
  }
</style>
