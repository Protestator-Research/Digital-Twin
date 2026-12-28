/**
 * Password argument of saveSettings. An empty input means "keep" (null); the stored password is removed
 * only when the user explicitly chose to remove it.
 */
export function passwordArgument(typed: string, remove: boolean): string | null {
  if (typed !== "") return typed;
  return remove ? "" : null;
}
