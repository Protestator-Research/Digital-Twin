<script lang="ts">
  import ProjectTree from "./ProjectTree.svelte";
</script>

<aside class="side" aria-label="Projects">
  <ProjectTree />
</aside>

<style>
  .side {
    grid-area: side;
    display: flex;
    flex-direction: column;
    min-width: 0;
    min-height: 0;
    background: var(--surface);
    border-right: 1px solid var(--line);
  }
</style>
