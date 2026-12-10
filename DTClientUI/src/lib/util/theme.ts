export type ThemeMode = "system" | "light" | "dark";
export type ResolvedTheme = "light" | "dark";

/** Reads a stored value; anything unknown means "system". */
export function parseThemeMode(raw: string | null | undefined): ThemeMode {
  return raw === "light" || raw === "dark" ? raw : "system";
}

/** The scheme to show for a mode, given the scheme of the operating system. */
export function resolveTheme(mode: ThemeMode, systemDark: boolean): ResolvedTheme {
  if (mode === "system") return systemDark ? "dark" : "light";
  return mode;
}
