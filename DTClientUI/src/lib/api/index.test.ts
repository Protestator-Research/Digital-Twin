import { afterEach, describe, expect, it, vi } from "vitest";

afterEach(() => {
  vi.unstubAllGlobals();
  vi.unstubAllEnvs();
  vi.resetModules();
});

describe("initBackend", () => {
  it("uses the mock outside Tauri in development", async () => {
    vi.stubGlobal("window", {});
    vi.stubEnv("DEV", true);
    const { initBackend, getBackend } = await import("./index");
    const { MockBackend } = await import("./mock");
    expect(await initBackend()).toBe(true);
    expect(getBackend()).toBeInstanceOf(MockBackend);
  });

  it("uses the Tauri backend inside Tauri", async () => {
    vi.stubGlobal("window", { __TAURI_INTERNALS__: {} });
    const { initBackend, getBackend } = await import("./index");
    const { MockBackend } = await import("./mock");
    expect(await initBackend()).toBe(true);
    expect(getBackend()).not.toBeInstanceOf(MockBackend);
  });

  it("has no backend outside Tauri in a production build", async () => {
    vi.stubGlobal("window", {});
    vi.stubEnv("DEV", false);
    const { initBackend, getBackend } = await import("./index");
    expect(await initBackend()).toBe(false);
    expect(() => getBackend()).toThrow();
  });
});
