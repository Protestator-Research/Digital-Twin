import { getBackend } from "../api";
import type { NodeInfo, TwinInfo, TwinSnapshot, TwinState, TwinUpdate } from "../api/types";
import { childPathIndex, mergeNodes, nodesToMap, visibleRows, type TreeRow } from "../util/tree";
import { notices } from "./notices.svelte";

/** UI state of one opened twin. The nodes are the merged view of the events of the core. */
export class TwinSession {
  readonly twinId: string;
  projectId: string;
  name = $state("");
  state = $state<TwinState>("subscribing");
  message = $state<string | null>(null);
  invalidMessages = $state(0);
  lastInvalid = $state<string | null>(null);
  nodes = $state.raw<Map<string, NodeInfo>>(new Map());
  /** Child paths by parent; rebuilt only when nodes were added. */
  index = $state.raw<Map<string, string[]>>(new Map());
  /** Revision of the newest snapshot or update applied. */
  revision = 0;
  selectedPath = $state<string | null>(null);
  /** Paths of collapsed nodes; everything else is expanded so that new nodes are visible at once. */
  collapsed = $state.raw<Set<string>>(new Set());

  private prevRows: TreeRow[] = [];
  rows = $derived.by(() => {
    const rows = visibleRows(this.nodes, this.collapsed, this.index, this.prevRows);
    this.prevRows = rows;
    return rows;
  });
  selected = $derived(this.selectedPath !== null ? (this.nodes.get(this.selectedPath) ?? null) : null);

  constructor(snapshot: TwinSnapshot) {
    this.twinId = snapshot.twinId;
    this.projectId = snapshot.projectId;
    this.applySnapshot(snapshot);
  }

  applySnapshot(s: TwinSnapshot): void {
    this.projectId = s.projectId;
    this.name = s.name;
    this.state = s.state;
    this.message = s.message;
    this.invalidMessages = s.invalidMessages;
    this.lastInvalid = s.lastInvalid;
    this.nodes = nodesToMap(s.nodes);
    this.index = childPathIndex(this.nodes);
    this.revision = s.revision;
  }

  /** Applies the update if it is newer than what the session has; returns whether it did. */
  applyUpdate(u: TwinUpdate): boolean {
    if (u.revision <= this.revision) return false;
    this.revision = u.revision;
    this.state = u.state;
    this.message = u.message;
    this.invalidMessages = u.invalidMessages;
    this.lastInvalid = u.lastInvalid;
    if (u.nodes.length > 0) {
      const added = u.nodes.some((n) => !this.nodes.has(n.path));
      this.nodes = mergeNodes(this.nodes, u.nodes);
      if (added) this.index = childPathIndex(this.nodes);
    }
    return true;
  }

  select(path: string | null): void {
    this.selectedPath = path;
  }

  setExpanded(path: string, expanded: boolean): void {
    const next = new Set(this.collapsed);
    if (expanded) next.delete(path);
    else next.add(path);
    this.collapsed = next;
  }
}

export class TwinsStore {
  sessions = $state.raw<TwinSession[]>([]);
  activeId = $state<string | null>(null);
  /** Twins whose openTwin call is running. */
  opening = $state.raw<Set<string>>(new Set());
  private readonly pending = new Map<string, TwinUpdate[]>();
  /** closeTwin calls that have not finished; a new open of the same twin waits for them. */
  private readonly closing = new Map<string, Promise<void>>();

  active = $derived(this.sessions.find((s) => s.twinId === this.activeId) ?? null);

  isOpen(twinId: string): boolean {
    return this.sessions.some((s) => s.twinId === twinId);
  }

  private setOpening(id: string, on: boolean): void {
    const next = new Set(this.opening);
    if (on) next.add(id);
    else next.delete(id);
    this.opening = next;
  }

  async open(twin: TwinInfo): Promise<void> {
    if (twin.problem !== null) return;
    if (this.isOpen(twin.id)) {
      this.activeId = twin.id;
      return;
    }
    if (this.opening.has(twin.id)) return;
    this.setOpening(twin.id, true);
    try {
      // The core may handle commands concurrently: openTwin must not overtake a pending closeTwin.
      const closing = this.closing.get(twin.id);
      if (closing) await closing;
      // Updates that arrive before the snapshot is registered are applied afterwards, in order.
      this.pending.set(twin.id, []);
      const snapshot = await getBackend().openTwin(twin.projectId, twin.id);
      const session = new TwinSession(snapshot);
      for (const u of this.pending.get(twin.id) ?? []) session.applyUpdate(u);
      this.sessions = [...this.sessions, session];
      this.activeId = session.twinId;
    } catch (e) {
      notices.push(e);
    } finally {
      this.pending.delete(twin.id);
      this.setOpening(twin.id, false);
    }
  }

  async close(twinId: string): Promise<void> {
    const i = this.sessions.findIndex((s) => s.twinId === twinId);
    if (i < 0) return;
    const rest = this.sessions.filter((s) => s.twinId !== twinId);
    this.sessions = rest;
    if (this.activeId === twinId) this.activeId = rest.length > 0 ? rest[Math.min(i, rest.length - 1)].twinId : null;
    const call = getBackend()
      .closeTwin(twinId)
      .catch((e) => notices.push(e))
      .finally(() => {
        if (this.closing.get(twinId) === call) this.closing.delete(twinId);
      });
    this.closing.set(twinId, call);
    await call;
  }

  activate(twinId: string): void {
    if (this.isOpen(twinId)) this.activeId = twinId;
  }

  handleUpdate(u: TwinUpdate): void {
    const session = this.sessions.find((s) => s.twinId === u.twinId);
    if (session) session.applyUpdate(u);
    else this.pending.get(u.twinId)?.push(u);
  }
}

export const twins = new TwinsStore();
