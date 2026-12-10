import { mount } from "svelte";
import "./app.css";
import App from "./App.svelte";
import { initBackend } from "./lib/api";
import NoShell from "./lib/components/NoShell.svelte";
import { theme } from "./lib/stores/theme.svelte";

const target = document.getElementById("app")!;

theme.init();

initBackend().then(
  (available) => {
    mount(available ? App : NoShell, { target });
  },
  (e: unknown) => {
    mount(NoShell, { target, props: { error: e instanceof Error ? e.message : String(e) } });
  },
);
