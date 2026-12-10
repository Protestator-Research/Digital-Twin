import type { NodeInfo } from "../api/types";

/**
 * Merges new or changed nodes by path; returns a new map and keeps the old one untouched.
 * A node is never replaced by one with a smaller sampleCount (that would be an older state).
 * Unchanged nodes keep their object identity.
 */
export function mergeNodes(current: ReadonlyMap<string, NodeInfo>, updates: readonly NodeInfo[]): Map<string, NodeInfo> {
  const next = new Map(current);
  for (const n of updates) {
    const old = next.get(n.path);
    if (old && n.sampleCount < old.sampleCount) continue;
    next.set(n.path, n);
  }
  return next;
}

export function nodesToMap(nodes: readonly NodeInfo[]): Map<string, NodeInfo> {
  return mergeNodes(new Map(), nodes);
}

export interface TreeRow {
  id: string;
  node: NodeInfo;
  level: number;
  expandable: boolean;
  expanded: boolean;
  parentId: string | null;
}

const collator = new Intl.Collator("en", { numeric: true, sensitivity: "base" });

/**
 * Child paths by parent path ("" = roots), sorted by name. Nodes whose parent is missing are treated as
 * roots. Only depends on which paths exist, so it has to be rebuilt only when nodes were added.
 */
export function childPathIndex(nodes: ReadonlyMap<string, NodeInfo>): Map<string, string[]> {
  const buckets = new Map<string, NodeInfo[]>();
  for (const n of nodes.values()) {
    const key = n.parent !== null && nodes.has(n.parent) ? n.parent : "";
    const list = buckets.get(key);
    if (list) list.push(n);
    else buckets.set(key, [n]);
  }
  const index = new Map<string, string[]>();
  for (const [key, list] of buckets) {
    list.sort((a, b) => collator.compare(a.name, b.name));
    index.set(
      key,
      list.map((n) => n.path),
    );
  }
  return index;
}

/**
 * Flat list of the visible rows in display order. Everything is expanded except the paths in `collapsed`.
 * Row objects of `prev` are reused when nothing about the row changed, so unchanged rows cause no updates.
 */
export function visibleRows(
  nodes: ReadonlyMap<string, NodeInfo>,
  collapsed: ReadonlySet<string>,
  index: ReadonlyMap<string, readonly string[]> = childPathIndex(nodes),
  prev: readonly TreeRow[] = [],
): TreeRow[] {
  const prevById = new Map<string, TreeRow>();
  for (const r of prev) prevById.set(r.id, r);
  const rows: TreeRow[] = [];
  const walk = (key: string, level: number, parentId: string | null) => {
    for (const path of index.get(key) ?? []) {
      const node = nodes.get(path);
      if (!node) continue;
      const expandable = (index.get(path)?.length ?? 0) > 0;
      const expanded = expandable && !collapsed.has(path);
      const old = prevById.get(path);
      const row =
        old && old.node === node && old.level === level && old.expandable === expandable && old.expanded === expanded && old.parentId === parentId
          ? old
          : { id: path, node, level, expandable, expanded, parentId };
      rows.push(row);
      if (expanded) walk(path, level + 1, path);
    }
  };
  walk("", 1, null);
  return rows;
}

/** Number of nodes below a path. */
export function descendantCount(nodes: ReadonlyMap<string, NodeInfo>, path: string): number {
  const index = childPathIndex(nodes);
  let count = 0;
  const walk = (p: string) => {
    for (const c of index.get(p) ?? []) {
      count++;
      walk(c);
    }
  };
  walk(path);
  return count;
}

export interface NavRow {
  id: string;
  expandable: boolean;
  expanded: boolean;
  parentId: string | null;
}

export interface NavResult {
  /** Row to move the focus to. */
  focus?: string;
  /** Row to expand or collapse. */
  toggle?: { id: string; expand: boolean };
  /** Row to activate (open or select). */
  activate?: string;
}

/** Keyboard model of a tree (WAI-ARIA tree pattern). Returns null if the key is not handled. */
export function treeNavigate(rows: readonly NavRow[], focusedId: string | null, key: string): NavResult | null {
  if (rows.length === 0) return null;
  const i = focusedId === null ? -1 : rows.findIndex((r) => r.id === focusedId);
  const cur = i >= 0 ? rows[i] : null;
  switch (key) {
    case "ArrowDown":
      return { focus: rows[Math.min(rows.length - 1, i + 1)].id };
    case "ArrowUp":
      return { focus: rows[Math.max(0, i - 1)].id };
    case "Home":
      return { focus: rows[0].id };
    case "End":
      return { focus: rows[rows.length - 1].id };
    case "ArrowRight":
      if (!cur) return { focus: rows[0].id };
      if (cur.expandable && !cur.expanded) return { toggle: { id: cur.id, expand: true } };
      if (cur.expandable && cur.expanded) return { focus: rows[i + 1].id };
      return {};
    case "ArrowLeft":
      if (!cur) return {};
      if (cur.expandable && cur.expanded) return { toggle: { id: cur.id, expand: false } };
      if (cur.parentId !== null) return { focus: cur.parentId };
      return {};
    case "Enter":
    case " ":
      return cur ? { activate: cur.id } : {};
    default:
      return null;
  }
}
