import { parseThemeMode, resolveTheme, type ResolvedTheme, type ThemeMode } from "../util/theme";

const STORAGE_KEY = "dtclient.theme";
const QUERY = "(prefers-color-scheme: dark)";

/** Colour scheme choice: follows the system or is fixed to light or dark. Kept in localStorage. */
class Theme {
  mode = $state<ThemeMode>("system");
  systemDark = $state(false);

  /** The scheme that is shown. */
  resolved = $derived<ResolvedTheme>(resolveTheme(this.mode, this.systemDark));

  /** Reads the stored mode and the system scheme, then applies. Call once at startup. */
  init(): void {
    try {
      this.mode = parseThemeMode(localStorage.getItem(STORAGE_KEY));
    } catch {
      this.mode = "system";
    }
    if (typeof window !== "undefined" && typeof window.matchMedia === "function") {
      const mq = window.matchMedia(QUERY);
      this.systemDark = mq.matches;
      mq.addEventListener("change", (e) => {
        this.systemDark = e.matches;
        this.apply();
      });
    }
    this.apply();
  }

  set(mode: ThemeMode): void {
    this.mode = mode;
    try {
      localStorage.setItem(STORAGE_KEY, mode);
    } catch {
      // Storage may be unavailable; the choice then lasts until the window closes.
    }
    this.apply();
  }

  /** Switches to the opposite of the scheme that is shown now. */
  toggle(): void {
    this.set(this.resolved === "dark" ? "light" : "dark");
  }

  /** Synchronous on purpose: charts read the CSS variables right after a change. */
  private apply(): void {
    if (typeof document !== "undefined") document.documentElement.dataset.theme = resolveTheme(this.mode, this.systemDark);
  }
}

export const theme = new Theme();
