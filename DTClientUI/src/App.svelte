<script lang="ts">
  import { onMount } from "svelte";
  import EmptyState from "./lib/components/EmptyState.svelte";
  import NoticeList from "./lib/components/NoticeList.svelte";
  import SettingsDialog from "./lib/components/SettingsDialog.svelte";
  import Sidebar from "./lib/components/Sidebar.svelte";
  import StatusBar from "./lib/components/StatusBar.svelte";
  import TabBar from "./lib/components/TabBar.svelte";
  import TopBar from "./lib/components/TopBar.svelte";
  import TwinView from "./lib/components/TwinView.svelte";
  import { app } from "./lib/stores/app.svelte";
  import { prefs } from "./lib/stores/prefs.svelte";
  import { twins } from "./lib/stores/twins.svelte";

  onMount(() => {
    void app.init();
    return () => app.dispose();
  });
</script>

<div class="shell" style:--side-w={`${prefs.sidebarWidth}px`}>
  <TopBar />
  <Sidebar />
  <main>
    <TabBar />
    <div class="content">
      {#if twins.active}
        {#key twins.active.twinId}
          <TwinView session={twins.active} />
        {/key}
      {:else}
        <EmptyState icon="twin" title="No twin opened">
          {#if app.projects.length > 0}
            Select a twin in the project tree to watch its variables.
          {:else if app.linked}
            Projects and twins appear on the left once they are loaded.
          {:else}
            Connect to the server, then open a twin from the project tree.
          {/if}
        </EmptyState>
      {/if}
    </div>
  </main>
  <StatusBar />
</div>

{#if app.settingsOpen}<SettingsDialog />{/if}
<NoticeList />

<style>
  .shell {
    display: grid;
    height: 100%;
    grid-template-columns: var(--side-w) 1fr;
    grid-template-rows: auto 1fr auto;
    grid-template-areas:
      "top top"
      "side main"
      "status status";
  }
  main {
    grid-area: main;
    display: flex;
    flex-direction: column;
    min-width: 0;
    min-height: 0;
  }
  .content {
    flex: 1;
    min-height: 0;
    background: var(--surface);
  }
</style>
