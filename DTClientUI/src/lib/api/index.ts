import type { Backend } from "./backend";
import { createTauriBackend } from "./tauri";

let backend: Backend | null = null;

/**
 * Chooses the backend once at startup: the Tauri backend inside the app; in a development server outside
 * Tauri the in-memory mock (loaded on demand, so it is not part of a production build); otherwise none.
 * Resolves true if a backend is available.
 */
export async function initBackend(): Promise<boolean> {
  if ("__TAURI_INTERNALS__" in window) {
    backend = createTauriBackend();
  } else if (import.meta.env.DEV) {
    const { MockBackend } = await import("./mock");
    backend = new MockBackend();
  } else {
    backend = null;
  }
  return backend !== null;
}

/** The backend chosen by `initBackend`. */
export function getBackend(): Backend {
  if (!backend) throw new Error("No backend: initBackend() has not succeeded.");
  return backend;
}
