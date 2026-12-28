/** DOM id fragment for any string: only letters, digits and "-"; every other character becomes _<hex>_. Injective. */
export function safeId(text: string): string {
  return Array.from(text, (c) => (/^[A-Za-z0-9-]$/.test(c) ? c : `_${c.codePointAt(0)!.toString(16)}_`)).join("");
}

/** Makes keys unique by appending #n to repeated ones, in order. */
export function uniqueKeys(keys: readonly string[]): string[] {
  const seen = new Map<string, number>();
  return keys.map((k) => {
    const n = seen.get(k) ?? 0;
    seen.set(k, n + 1);
    return n === 0 ? k : `${k}#${n}`;
  });
}
