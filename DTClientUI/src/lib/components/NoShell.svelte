<script lang="ts">
  /** Set when the app could not start; otherwise the hint for running outside the desktop shell is shown. */
  let { error }: { error?: string } = $props();
</script>

<main>
  <h1>Digital Twin Client</h1>
  {#if error}
    <p role="alert">The app could not start. {error}</p>
  {:else}
    <p>This app has to run in the desktop shell. Start it with the Tauri application instead of opening it in a browser.</p>
  {/if}
</main>

<style>
  main {
    max-width: 48ch;
    margin: 18vh auto 0;
    padding: 0 20px;
  }
  h1 {
    font-size: 16px;
    margin: 0 0 8px;
  }
  p {
    margin: 0;
    color: var(--ink-2);
    overflow-wrap: anywhere;
  }
</style>
