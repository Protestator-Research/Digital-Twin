import type { Backend } from "../api/backend";

export function deferred<T>() {
  let resolve!: (v: T) => void;
  let reject!: (e: unknown) => void;
  const promise = new Promise<T>((res, rej) => {
    resolve = res;
    reject = rej;
  });
  return { promise, resolve, reject };
}

/** A Backend whose methods all reject, to be overridden per test. */
export function stubBackend(overrides: Partial<Backend> = {}): Backend {
  const no = () => Promise.reject({ kind: "internal", message: "not stubbed" });
  return {
    getSettings: no,
    saveSettings: no,
    connect: no,
    disconnect: no,
    getStatus: no,
    listProjects: no,
    openTwin: no,
    closeTwin: no,
    getTwin: no,
    getSamples: no,
    subscribe: no,
    pickCaFile: no,
    ...overrides,
  } as Backend;
}
