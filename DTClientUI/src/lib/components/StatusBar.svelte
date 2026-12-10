<script lang="ts">
  import type { LinkStatus } from "../api/types";
  import { app } from "../stores/app.svelte";
  import { linkStateLabel } from "../util/format";

  const items = $derived<{ name: string; link: LinkStatus }[]>([
    { name: "REST", link: app.status.rest },
    { name: "MQTT", link: app.status.mqtt },
  ]);
</script>

<footer class="status" aria-label="Connection status">
  {#each items as item (item.name)}
    <div class="item" role="status" title={item.link.message ?? undefined}>
      <span class="dot {item.link.state}" aria-hidden="true"></span>
      <span class="name">{item.name}</span>
      <span class="state">{linkStateLabel(item.link.state)}</span>
      {#if item.link.message}<span class="msg">{item.link.message}</span>{/if}
    </div>
  {/each}
</footer>

<style>
  .status {
    grid-area: status;
    display: flex;
    align-items: center;
    gap: 22px;
    height: 26px;
    padding: 0 12px;
    background: var(--surface);
    border-top: 1px solid var(--line);
    font-size: 12px;
    color: var(--ink-2);
  }
  .item {
    display: flex;
    align-items: center;
    gap: 6px;
    min-width: 0;
  }
  .name {
    font-weight: 650;
    color: var(--ink);
  }
  .msg {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    max-width: 46ch;
    color: var(--ink-2);
  }
  .msg::before {
    content: "\2013\00a0";
  }
  .dot {
    width: 8px;
    height: 8px;
    border-radius: 50%;
    background: var(--ink-3);
    flex: none;
  }
  .dot.connected {
    background: var(--ok);
  }
  .dot.connecting {
    background: var(--info);
  }
  .dot.refused,
  .dot.tls_error,
  .dot.error {
    background: var(--danger);
  }
</style>
