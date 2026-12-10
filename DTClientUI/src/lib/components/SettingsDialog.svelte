<script lang="ts">
  import { onMount, tick } from "svelte";
  import type { MqttProtocol, Settings, SettingsView } from "../api/types";
  import { app } from "../stores/app.svelte";
  import { theme } from "../stores/theme.svelte";
  import { errorText, toBackendError } from "../util/errors";
  import { passwordArgument } from "../util/password";
  import { parseThemeMode } from "../util/theme";
  import Icon from "./Icon.svelte";
  import PasswordField from "./PasswordField.svelte";

  let dialog: HTMLDialogElement;
  let opener: Element | null = null;

  let phase = $state<"loading" | "ready" | "error">("loading");
  let loadError = $state("");
  let view = $state.raw<SettingsView | null>(null);
  let draft = $state<Settings | null>(null);
  let restPw = $state("");
  let restRemove = $state(false);
  let mqttPw = $state("");
  let mqttRemove = $state(false);
  let saving = $state(false);
  /** Error of saving or of the file dialog; shown inside the dialog, because the message list is behind it. */
  let formError = $state("");

  const portValid = $derived(draft !== null && Number.isInteger(draft.mqttPort) && draft.mqttPort >= 1 && draft.mqttPort <= 65535);
  const urlValid = $derived(draft !== null && /^https?:\/\/\S+/.test(draft.restBaseUrl.trim()));
  const hostValid = $derived(draft !== null && draft.mqttHost.trim() !== "");
  const valid = $derived(portValid && urlValid && hostValid);

  function close() {
    app.settingsOpen = false;
  }

  /** Moves the focus into the dialog content after a state change removed the focused button. */
  async function focusAfterRetry(selector: string) {
    await tick();
    dialog.querySelector<HTMLElement>(selector)?.focus();
  }

  async function load() {
    phase = "loading";
    loadError = "";
    void focusAfterRetry(".loading");
    try {
      const v = await app.loadSettings();
      view = v;
      draft = { ...v.settings };
      restPw = mqttPw = "";
      restRemove = mqttRemove = false;
      phase = "ready";
      void focusAfterRetry(".content input, .content select");
    } catch (e) {
      loadError = errorText(toBackendError(e));
      phase = "error";
      void focusAfterRetry("[data-retry]");
    }
  }

  onMount(() => {
    opener = document.activeElement;
    dialog.showModal();
    void load();
    return () => {
      if (dialog.open) dialog.close();
      if (opener instanceof HTMLElement) opener.focus();
    };
  });

  async function save(e: SubmitEvent) {
    e.preventDefault();
    if (!draft || !valid || saving) return;
    saving = true;
    formError = "";
    try {
      await app.saveSettings(
        { ...draft, restBaseUrl: draft.restBaseUrl.trim(), mqttHost: draft.mqttHost.trim(), mqttCaFile: draft.mqttCaFile.trim() },
        passwordArgument(restPw, restRemove),
        draft.mqttUseRestLogin ? null : passwordArgument(mqttPw, mqttRemove),
      );
      close();
    } catch (err) {
      formError = errorText(toBackendError(err));
    } finally {
      saving = false;
    }
  }

  async function browse() {
    formError = "";
    try {
      const file = await app.pickCaFile();
      if (file !== null && draft) draft.mqttCaFile = file;
    } catch (err) {
      formError = errorText(toBackendError(err));
    }
  }
</script>

<dialog bind:this={dialog} aria-labelledby="settings-title" oncancel={(e) => { e.preventDefault(); close(); }}>
  <form onsubmit={save}>
    <header>
      <h2 id="settings-title">Settings</h2>
      <button class="btn icon ghost" type="button" aria-label="Close settings" onclick={close}><Icon name="close" /></button>
    </header>

    {#if phase === "ready" && draft && view}
      <div class="content">
        {#if view.warnings.length > 0 || view.passwordStorage === "memory_only"}
          <ul class="warnings" aria-label="Warnings">
            {#if view.passwordStorage === "memory_only"}
              <li><Icon name="warning" size={14} /> <span>No system keychain is available. Passwords are kept only until the app closes.</span></li>
            {/if}
            {#each view.warnings as w (w)}
              <li><Icon name="warning" size={14} /> <span>{w}</span></li>
            {/each}
          </ul>
        {/if}

        <fieldset>
          <legend>SysML v2 server (REST)</legend>
          <label class="field">
            <span>Base URL</span>
            <input type="url" bind:value={draft.restBaseUrl} placeholder="https://host/api/" required aria-invalid={!urlValid} />
            {#if !urlValid}<small class="err">Enter a full URL starting with http:// or https://.</small>{/if}
          </label>
          <label class="field">
            <span>User</span>
            <input type="text" bind:value={draft.restUser} autocomplete="off" spellcheck="false" />
          </label>
          <PasswordField id="rest-pw" label="Password" stored={view.restPasswordSet} bind:value={restPw} bind:remove={restRemove} />
        </fieldset>

        <fieldset>
          <legend>Broker (MQTT)</legend>
          <div class="row">
            <label class="field grow">
              <span>Host</span>
              <input type="text" bind:value={draft.mqttHost} spellcheck="false" aria-invalid={!hostValid} />
            </label>
            <label class="field port">
              <span>Port</span>
              <input type="number" min="1" max="65535" bind:value={draft.mqttPort} aria-invalid={!portValid} />
            </label>
            <label class="field proto">
              <span>Version</span>
              <select
                value={draft.mqttProtocol}
                onchange={(e) => {
                  if (draft) draft.mqttProtocol = e.currentTarget.value as MqttProtocol;
                }}
              >
                <option value="3.1.1">3.1.1</option>
                <option value="5">5</option>
              </select>
            </label>
          </div>
          {#if !portValid}<small class="err">The port must be a number from 1 to 65535.</small>{/if}

          <label class="check">
            <input type="checkbox" bind:checked={draft.mqttUseRestLogin} />
            <span>Use the REST login for MQTT</span>
          </label>

          {#if !draft.mqttUseRestLogin}
            <label class="field">
              <span>MQTT user</span>
              <input type="text" bind:value={draft.mqttUser} autocomplete="off" spellcheck="false" />
            </label>
            <PasswordField id="mqtt-pw" label="MQTT password" stored={view.mqttPasswordSet} bind:value={mqttPw} bind:remove={mqttRemove} />
          {/if}

          <label class="check">
            <input type="checkbox" role="switch" bind:checked={draft.mqttUseTls} />
            <span>Encrypt the connection with TLS</span>
          </label>
          {#if draft.mqttUseTls}
            <div class="field">
              <label for="ca-file">CA file</label>
              <div class="inline">
                <input id="ca-file" type="text" bind:value={draft.mqttCaFile} placeholder="Empty: certificates of the operating system" spellcheck="false" />
                <button class="btn" type="button" onclick={browse}>Browse</button>
              </div>
              <small>The broker certificate is always verified.</small>
            </div>
          {/if}
        </fieldset>

        <fieldset>
          <legend>Appearance</legend>
          <label class="field">
            <span>Theme</span>
            <select value={theme.mode} onchange={(e) => theme.set(parseThemeMode(e.currentTarget.value))}>
              <option value="system">System</option>
              <option value="light">Light</option>
              <option value="dark">Dark</option>
            </select>
            <small>Applies immediately.</small>
          </label>
        </fieldset>
        <p class="note">Connection settings apply the next time you connect.</p>
        {#if formError}
          <p class="form-error" role="alert"><Icon name="alert" /> <span>{formError}</span></p>
        {/if}
      </div>
      <footer>
        <button class="btn" type="button" onclick={close}>Cancel</button>
        <button class="btn primary" type="submit" disabled={!valid || saving}>
          {#if saving}<Icon name="spinner" />{/if}Save
        </button>
      </footer>
    {:else if phase === "loading"}
      <div class="content"><p class="loading" tabindex="-1"><Icon name="spinner" /> Loading settings</p></div>
      <footer><button class="btn" type="button" onclick={close}>Cancel</button></footer>
    {:else}
      <div class="content">
        <p class="form-error" role="alert"><Icon name="alert" /> <span>The settings could not be loaded. {loadError}</span></p>
      </div>
      <footer>
        <button class="btn" type="button" onclick={close}>Close</button>
        <button class="btn primary" type="button" data-retry onclick={load}>Retry</button>
      </footer>
    {/if}
  </form>
</dialog>

<style>
  dialog {
    width: min(560px, calc(100vw - 32px));
    max-height: calc(100vh - 40px);
    padding: 0;
    border: 1px solid var(--line-strong);
    border-radius: 6px;
    background: var(--surface);
    color: var(--ink);
    box-shadow: var(--shadow);
  }
  dialog::backdrop {
    background: rgba(8, 12, 15, 0.5);
  }
  form {
    display: flex;
    flex-direction: column;
    max-height: calc(100vh - 42px);
  }
  header,
  footer {
    display: flex;
    align-items: center;
    padding: 10px 14px;
  }
  header {
    justify-content: space-between;
    border-bottom: 1px solid var(--line);
    padding-right: 8px;
  }
  h2 {
    margin: 0;
    font-size: 15px;
  }
  footer {
    justify-content: flex-end;
    gap: 8px;
    border-top: 1px solid var(--line);
  }
  .content {
    padding: 12px 14px;
    overflow: auto;
    display: flex;
    flex-direction: column;
    gap: 14px;
  }
  fieldset {
    margin: 0;
    padding: 10px 12px 12px;
    border: 1px solid var(--line);
    border-radius: var(--radius);
    display: flex;
    flex-direction: column;
    gap: 10px;
    min-width: 0;
  }
  legend {
    padding: 0 6px;
    font-weight: 650;
  }
  .field {
    display: flex;
    flex-direction: column;
    gap: 3px;
    min-width: 0;
  }
  .field > span,
  .field > label {
    color: var(--ink-2);
    font-size: 12px;
  }
  .row {
    display: flex;
    gap: 10px;
  }
  .grow {
    flex: 1;
  }
  .port {
    width: 84px;
  }
  .proto {
    width: 84px;
  }
  .inline {
    display: flex;
    gap: 6px;
  }
  .inline input {
    flex: 1;
    min-width: 0;
  }
  input[type="text"],
  input[type="url"],
  input[type="number"],
  select {
    height: 28px;
    padding: 0 8px;
    border: 1px solid var(--line-strong);
    border-radius: var(--radius);
    background: var(--bg);
    width: 100%;
  }
  input[aria-invalid="true"] {
    border-color: var(--danger);
  }
  input:focus-visible,
  select:focus-visible {
    outline-offset: 0;
  }
  small {
    color: var(--ink-3);
    font-size: 11.5px;
  }
  small.err {
    color: var(--danger);
  }
  .check {
    display: flex;
    align-items: center;
    gap: 8px;
  }
  .check input {
    margin: 0;
  }
  input[role="switch"] {
    appearance: none;
    width: 30px;
    height: 16px;
    border-radius: 8px;
    background: var(--line-strong);
    position: relative;
    cursor: pointer;
    transition: background 0.12s;
  }
  input[role="switch"]::after {
    content: "";
    position: absolute;
    top: 2px;
    left: 2px;
    width: 12px;
    height: 12px;
    border-radius: 50%;
    background: var(--surface);
    transition: transform 0.12s;
  }
  input[role="switch"]:checked {
    background: var(--accent);
  }
  input[role="switch"]:checked::after {
    transform: translateX(14px);
  }
  .warnings {
    margin: 0;
    padding: 8px 10px;
    list-style: none;
    display: flex;
    flex-direction: column;
    gap: 5px;
    background: var(--warn-bg);
    color: var(--warn);
    border-radius: var(--radius);
  }
  .warnings li {
    display: flex;
    gap: 7px;
    align-items: flex-start;
  }
  .warnings :global(svg) {
    flex: none;
    margin-top: 2px;
  }
  .warnings span {
    color: var(--ink);
  }
  .loading {
    display: flex;
    gap: 8px;
    align-items: center;
    margin: 0;
    color: var(--ink-2);
  }
  .form-error {
    display: flex;
    gap: 7px;
    align-items: flex-start;
    margin: 0;
    padding: 8px 10px;
    border-radius: var(--radius);
    background: var(--danger-bg);
    color: var(--danger);
  }
  .form-error span {
    color: var(--ink);
    overflow-wrap: anywhere;
  }
  .form-error :global(svg) {
    flex: none;
    margin-top: 2px;
  }
  .note {
    margin: 0;
    color: var(--ink-3);
    font-size: 12px;
  }
</style>
