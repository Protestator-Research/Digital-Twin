import { describe, expect, it } from "vitest";
import type { NodeInfo } from "../api/types";
import { childPathIndex, descendantCount, mergeNodes, nodesToMap, treeNavigate, visibleRows } from "./tree";

function node(path: string, kind: NodeInfo["kind"] = "variable", extra: Partial<NodeInfo> = {}): NodeInfo {
  const parts = path.split("/");
  return {
    path,
    name: parts[parts.length - 1],
    parent: parts.length > 1 ? parts.slice(0, -1).join("/") : null,
    kind,
    valueType: kind === "variable" ? "real" : null,
    latest: null,
    sampleCount: 0,
    warning: null,
    ...extra,
  };
}

const base = nodesToMap([node("A", "group"), node("A/x"), node("A/y"), node("B", "group"), node("B/c", "group"), node("B/c/z")]);

describe("mergeNodes", () => {
  it("adds new nodes and replaces changed ones by path without touching the input", () => {
    const merged = mergeNodes(base, [node("A/x", "variable", { sampleCount: 5 }), node("C", "group")]);
    expect(merged.get("A/x")?.sampleCount).toBe(5);
    expect(merged.has("C")).toBe(true);
    expect(base.get("A/x")?.sampleCount).toBe(0);
    expect(base.has("C")).toBe(false);
    expect(merged.size).toBe(base.size + 1);
  });
});

describe("mergeNodes ordering", () => {
  it("never replaces a node by one with a smaller sampleCount", () => {
    const cur = nodesToMap([node("a", "variable", { sampleCount: 10 })]);
    const merged = mergeNodes(cur, [node("a", "variable", { sampleCount: 7 })]);
    expect(merged.get("a")?.sampleCount).toBe(10);
    expect(mergeNodes(cur, [node("a", "variable", { sampleCount: 10, warning: "w" })]).get("a")?.warning).toBe("w");
  });
  it("keeps the identity of unchanged nodes", () => {
    const merged = mergeNodes(base, [node("C", "group")]);
    expect(merged.get("A/x")).toBe(base.get("A/x"));
  });
});

describe("visibleRows", () => {
  it("reuses row objects that did not change", () => {
    const first = visibleRows(base, new Set());
    const changed = mergeNodes(base, [node("A/x", "variable", { sampleCount: 3 })]);
    const second = visibleRows(changed, new Set(), childPathIndex(changed), first);
    expect(second.map((r) => r.id)).toEqual(first.map((r) => r.id));
    expect(second.filter((r, i) => r === first[i]).map((r) => r.id)).toEqual(["A", "A/y", "B", "B/c", "B/c/z"]);
    expect(second[1]).not.toBe(first[1]);
    expect(second[1].node.sampleCount).toBe(3);
  });
  it("does not reuse a row when its parent arrives after it (level and parent change)", () => {
    const orphan = nodesToMap([node("a/b")]);
    const first = visibleRows(orphan, new Set());
    expect(first[0]).toMatchObject({ id: "a/b", level: 1, parentId: null });
    const both = mergeNodes(orphan, [node("a", "group")]);
    const second = visibleRows(both, new Set(), childPathIndex(both), first);
    expect(second.map((r) => r.id)).toEqual(["a", "a/b"]);
    expect(second[1]).not.toBe(first[0]);
    expect(second[1]).toMatchObject({ level: 2, parentId: "a", expandable: false });
    expect(second[1].node).toBe(first[0].node);
  });
  it("does not reuse a row when the node becomes expandable", () => {
    const single = nodesToMap([node("v")]);
    const first = visibleRows(single, new Set());
    expect(first[0].expandable).toBe(false);
    const withChild = mergeNodes(single, [node("v/f", "function")]);
    const second = visibleRows(withChild, new Set(), childPathIndex(withChild), first);
    expect(second[0]).not.toBe(first[0]);
    expect(second[0]).toMatchObject({ id: "v", expandable: true, expanded: true });
    expect(second[0].node).toBe(first[0].node);
  });
  it("creates a new row when the expansion changes", () => {
    const first = visibleRows(base, new Set());
    const second = visibleRows(base, new Set(["A"]), childPathIndex(base), first);
    expect(second[0]).not.toBe(first[0]);
    expect(second[0].expanded).toBe(false);
  });

  it("lists parents before children, sorted naturally by name", () => {
    const m = nodesToMap([node("n", "group"), node("n/item10"), node("n/item2"), node("n/item1")]);
    expect(visibleRows(m, new Set()).map((r) => r.id)).toEqual(["n", "n/item1", "n/item2", "n/item10"]);
  });

  it("expands everything by default and hides the children of collapsed nodes", () => {
    expect(visibleRows(base, new Set()).map((r) => r.id)).toEqual(["A", "A/x", "A/y", "B", "B/c", "B/c/z"]);
    const rows = visibleRows(base, new Set(["B"]));
    expect(rows.map((r) => r.id)).toEqual(["A", "A/x", "A/y", "B"]);
    expect(rows[3]).toMatchObject({ expandable: true, expanded: false, level: 1 });
  });

  it("reports levels, parents and expandable flags", () => {
    const rows = visibleRows(base, new Set());
    const z = rows.find((r) => r.id === "B/c/z")!;
    expect(z).toMatchObject({ level: 3, parentId: "B/c", expandable: false });
  });

  it("makes a function under a variable a child of that variable", () => {
    const m = nodesToMap([node("v"), node("v/f", "function")]);
    const rows = visibleRows(m, new Set());
    expect(rows[0]).toMatchObject({ id: "v", expandable: true });
    expect(rows[1]).toMatchObject({ id: "v/f", level: 2 });
  });

  it("treats a node with a missing parent as a root", () => {
    const m = nodesToMap([node("a/b")]);
    expect(visibleRows(m, new Set()).map((r) => [r.id, r.level])).toEqual([["a/b", 1]]);
  });
});

describe("descendantCount", () => {
  it("counts all nodes below a path", () => {
    expect(descendantCount(base, "B")).toBe(2);
    expect(descendantCount(base, "A/x")).toBe(0);
  });
});

describe("treeNavigate", () => {
  const rows = visibleRows(base, new Set(["B"]));
  it("moves with the arrow keys and stays inside the list", () => {
    expect(treeNavigate(rows, "A", "ArrowDown")).toEqual({ focus: "A/x" });
    expect(treeNavigate(rows, "B", "ArrowDown")).toEqual({ focus: "B" });
    expect(treeNavigate(rows, "A", "ArrowUp")).toEqual({ focus: "A" });
    expect(treeNavigate(rows, "A/y", "Home")).toEqual({ focus: "A" });
    expect(treeNavigate(rows, "A", "End")).toEqual({ focus: "B" });
  });
  it("expands, enters and collapses with right and left", () => {
    expect(treeNavigate(rows, "B", "ArrowRight")).toEqual({ toggle: { id: "B", expand: true } });
    expect(treeNavigate(rows, "A", "ArrowRight")).toEqual({ focus: "A/x" });
    expect(treeNavigate(rows, "A", "ArrowLeft")).toEqual({ toggle: { id: "A", expand: false } });
    expect(treeNavigate(rows, "A/x", "ArrowLeft")).toEqual({ focus: "A" });
  });
  it("activates with Enter and Space, ignores other keys", () => {
    expect(treeNavigate(rows, "A/x", "Enter")).toEqual({ activate: "A/x" });
    expect(treeNavigate(rows, "A/x", " ")).toEqual({ activate: "A/x" });
    expect(treeNavigate(rows, "A/x", "q")).toBeNull();
    expect(treeNavigate([], null, "ArrowDown")).toBeNull();
  });
  it("starts at the top when nothing is focused", () => {
    expect(treeNavigate(rows, null, "ArrowDown")).toEqual({ focus: "A" });
  });
});
