<script lang="ts">
  import type { TwinSession } from "../stores/twins.svelte";
  import { formatCount, twinStateLabel } from "../util/format";
  import Icon from "./Icon.svelte";

  let { session }: { session: TwinSession } = $props();

  const stateText: Record<string, string> = {
    subscribing: "Subscribing to the topics of this twin.",
    loading: "Receiving the initial values. The tree grows as messages arrive.",
    no_data: "The twin sent no messages.",
    offline: "The MQTT connection is down. The values shown are the last ones received.",
    failed: "The twin could not be opened.",
  };

  const tone = $derived(
    session.state === "failed" ? "danger" : session.state === "no_data" || session.state === "offline" ? "warn" : "info",
  );
</script>

{#if session.state !== "live"}
  <div class="banner {tone}" role={session.state === "failed" ? "alert" : "status"}>
    <Icon name={session.state === "subscribing" || session.state === "loading" ? "spinner" : tone === "danger" ? "alert" : "warning"} />
    <span class="head">{twinStateLabel(session.state)}</span>
    <span class="msg">{session.message ?? stateText[session.state]}</span>
  </div>
{/if}
{#if session.invalidMessages > 0}
  <div class="banner warn" role="status">
    <Icon name="warning" />
    <span class="head">{formatCount(session.invalidMessages)} invalid {session.invalidMessages === 1 ? "message" : "messages"}</span>
    {#if session.lastInvalid}<span class="msg mono" title={session.lastInvalid}>Last: {session.lastInvalid}</span>{/if}
  </div>
{/if}

<style>
  .banner {
    display: flex;
    align-items: center;
    gap: 8px;
    padding: 6px 12px;
    border-bottom: 1px solid var(--line);
    min-height: 30px;
  }
  .banner.info {
    background: var(--info-bg);
    color: var(--info);
  }
  .banner.warn {
    background: var(--warn-bg);
    color: var(--warn);
  }
  .banner.danger {
    background: var(--danger-bg);
    color: var(--danger);
  }
  .head {
    font-weight: 650;
    white-space: nowrap;
  }
  .msg {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    color: var(--ink);
  }
  .msg:not(.mono) {
    font-family: inherit;
  }
</style>
