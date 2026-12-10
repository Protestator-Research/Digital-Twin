import type { BackendError, BackendErrorKind } from "../api/types";
import { errorHint, errorTitle, toBackendError } from "../util/errors";

export interface Notice {
  id: number;
  /** "error" for failed calls, "info" for a calm hint that goes away by itself. */
  level: "error" | "info";
  kind: BackendErrorKind;
  title: string;
  detail: string;
  hint: string;
}

/** Dismissible messages for errors of the backend. */
class Notices {
  items = $state.raw<Notice[]>([]);
  private nextId = 1;

  push(error: unknown): void {
    const e: BackendError = toBackendError(error);
    // The same message twice in a row adds nothing.
    if (this.items.some((n) => n.level === "error" && n.kind === e.kind && n.detail === e.message)) return;
    const notice: Notice = {
      id: this.nextId++,
      level: "error",
      kind: e.kind,
      title: errorTitle(e.kind),
      detail: e.message,
      hint: errorHint(e.kind),
    };
    this.items = [...this.items, notice].slice(-4);
  }

  /** Shows a hint that is not an error; returns its id for `dismiss`. */
  info(title: string, detail: string): number {
    const id = this.nextId++;
    const notice: Notice = { id, level: "info", kind: "internal", title, detail, hint: "" };
    this.items = [...this.items, notice].slice(-4);
    return id;
  }

  dismiss(id: number): void {
    this.items = this.items.filter((n) => n.id !== id);
  }

  clear(): void {
    this.items = [];
  }
}

export const notices = new Notices();
