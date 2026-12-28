<script lang="ts">
  import { app } from "../stores/app.svelte";
  import { theme } from "../stores/theme.svelte";
  import Icon from "./Icon.svelte";
</script>

<header class="bar">
  <h1>Digital Twin Client</h1>
  <div class="actions">
    {#if app.linked || app.connecting}
      <button class="btn" type="button" onclick={() => app.disconnect()} disabled={app.disconnecting}>
        <Icon name={app.disconnecting ? "spinner" : "unplug"} />
        Disconnect
      </button>
    {:else}
      <button class="btn primary" type="button" onclick={() => app.connect()} disabled={app.busy}>
        <Icon name={app.busy ? "spinner" : "plug"} />
        Connect
      </button>
    {/if}
    <button
      class="btn icon"
      type="button"
      aria-label={theme.resolved === "dark" ? "Switch to light mode" : "Switch to dark mode"}
      title={theme.resolved === "dark" ? "Switch to light mode" : "Switch to dark mode"}
      onclick={() => theme.toggle()}
    >
      <Icon name={theme.resolved === "dark" ? "sun" : "moon"} />
    </button>
    <button class="btn" type="button" onclick={() => (app.settingsOpen = true)}>
      <Icon name="settings" />
      Settings
    </button>
  </div>
</header>

<style>
  .bar {
    grid-area: top;
    display: flex;
    align-items: center;
    justify-content: space-between;
    padding: 0 10px 0 14px;
    height: 42px;
    background: var(--surface);
    border-bottom: 1px solid var(--line);
  }
  h1 {
    margin: 0;
    font-size: 13px;
    font-weight: 650;
    letter-spacing: 0.01em;
  }
  .actions {
    display: flex;
    gap: 6px;
  }
</style>
