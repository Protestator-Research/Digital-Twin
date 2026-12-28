<script lang="ts">
  import { tick } from "svelte";

  let {
    id,
    label,
    stored,
    value = $bindable(""),
    remove = $bindable(false),
  }: { id: string; label: string; stored: boolean; value: string; remove: boolean } = $props();

  let input: HTMLInputElement | undefined = $state();
  let undo: HTMLButtonElement | undefined = $state();

  // The focused button disappears when the state flips: move the focus to the control that replaces it.
  async function markRemoved() {
    remove = true;
    await tick();
    undo?.focus();
  }

  async function undoRemove() {
    remove = false;
    await tick();
    input?.focus();
  }
</script>

<div class="field">
  {#if remove}
    <span class="label" id={`${id}-label`}>{label}</span>
    <div class="removing" role="group" aria-labelledby={`${id}-label`}>
      <span>The stored password will be removed when you save.</span>
      <button class="btn" type="button" bind:this={undo} onclick={undoRemove}>Undo</button>
    </div>
  {:else}
    <label class="label" for={id}>{label}</label>
    <div class="inline">
      <input
        {id}
        bind:this={input}
        type="password"
        autocomplete="off"
        bind:value
        placeholder={stored ? "Stored. Type to replace." : "Not set"}
      />
      {#if stored && value === ""}
        <button class="btn" type="button" onclick={markRemoved}>Remove</button>
      {/if}
    </div>
    <small>
      {#if value !== ""}
        The new password is stored when you save.
      {:else}
        {stored ? "A password is stored. Leave the field empty to keep it." : "No password is stored."}
      {/if}
    </small>
  {/if}
</div>

<style>
  .field {
    display: flex;
    flex-direction: column;
    gap: 3px;
    min-width: 0;
  }
  .label {
    color: var(--ink-2);
    font-size: 12px;
  }
  .inline,
  .removing {
    display: flex;
    gap: 6px;
    align-items: center;
  }
  .removing {
    min-height: 28px;
    padding: 0 0 0 8px;
    border: 1px solid var(--warn);
    border-radius: var(--radius);
    background: var(--warn-bg);
    justify-content: space-between;
  }
  .removing .btn {
    height: 26px;
    margin: 1px;
  }
  input {
    flex: 1;
    min-width: 0;
    height: 28px;
    padding: 0 8px;
    border: 1px solid var(--line-strong);
    border-radius: var(--radius);
    background: var(--bg);
  }
  input:focus-visible {
    outline-offset: 0;
  }
  small {
    color: var(--ink-3);
    font-size: 11.5px;
  }
</style>
