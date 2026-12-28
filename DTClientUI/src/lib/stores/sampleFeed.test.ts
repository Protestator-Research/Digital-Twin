import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import type { Backend } from "../api/backend";
import { MockBackend } from "../api/mock";
import type { SamplePage } from "../api/types";
import { deferred, stubBackend } from "./testing";

const holder = vi.hoisted(() => ({ backend: null as unknown as Backend }));
vi.mock("../api", () => ({ getBackend: () => holder.backend }));

import { SampleFeed } from "./sampleFeed.svelte";

const wait = (ms: number) => new Promise((r) => setTimeout(r, ms));
const PATH = "Line/Sensors/vibration";

async function mockWith(options: ConstructorParameters<typeof MockBackend>[0] = {}) {
  let t = 1_700_000_000_000;
  const backend = new MockBackend({ latencyMs: 0, autoTick: false, now: () => t, ...options });
  await backend.connect();
  await backend.openTwin("p-factory", "t-conveyor");
  const advance = (ms: number) => {
    t += ms;
    backend.tick(t);
  };
  advance(2000);
  const count = async () => (await backend.getTwin("t-conveyor")).nodes.find((n) => n.path === PATH)!.sampleCount;
  return { backend, advance, count };
}

beforeEach(() => {
  holder.backend = stubBackend();
});
afterEach(() => vi.useRealTimers());

describe("SampleFeed with the mock", () => {
  it("loads existing samples in pages, then fetches increments after notify", async () => {
    const { backend, advance, count } = await mockWith();
    holder.backend = backend;
    advance(120_000); // 20/s for two minutes: more than one page
    const total = await count();
    expect(total).toBeGreaterThan(2000);

    const feed = new SampleFeed("t-conveyor", PATH);
    expect(feed.loading).toBe(true);
    await vi.waitFor(() => expect(feed.loading).toBe(false));
    expect(feed.samples).toHaveLength(total);
    expect(feed.samples[0].seq).toBe(1);
    expect(feed.samples.at(-1)!.seq).toBe(total);

    advance(5000);
    const newTotal = await count();
    feed.notify(newTotal);
    await vi.waitFor(() => expect(feed.samples.at(-1)!.seq).toBe(newTotal));
    expect(feed.samples.map((s) => s.seq)).toEqual(Array.from({ length: newTotal }, (_, i) => i + 1));
    const v = feed.version;
    feed.notify(newTotal); // nothing new
    await wait(400);
    expect(feed.version).toBe(v);
    feed.dispose();
  });

  it("caps the buffer at 10 000 samples and counts the dropped rows", async () => {
    const { backend, advance } = await mockWith({ sampleCap: 20_000 });
    holder.backend = backend;
    advance(700_000); // about 14 000 fast samples
    const feed = new SampleFeed("t-conveyor", PATH);
    await vi.waitFor(() => expect(feed.loading).toBe(false), { timeout: 5000 });
    expect(feed.samples).toHaveLength(10_000);
    expect(feed.samples.at(-1)!.seq).toBeGreaterThan(10_000);
    expect(feed.droppedTotal).toBeGreaterThan(0);
    expect(feed.droppedTotal + feed.samples.length).toBe(feed.samples.at(-1)!.seq);
    feed.dispose();
  });
});

describe("SampleFeed with a stub", () => {
  const page = (from: number, to: number): SamplePage => ({
    samples: Array.from({ length: to - from + 1 }, (_, i) => ({ seq: from + i, timeMs: from + i, value: null, parameters: null })),
    oldestSeq: from,
    newestSeq: to,
  });

  it("ignores a reply that arrives after dispose", async () => {
    const d = deferred<SamplePage>();
    holder.backend = stubBackend({ getSamples: () => d.promise });
    const feed = new SampleFeed("t", "p");
    feed.dispose();
    d.resolve(page(1, 5));
    await wait(5);
    expect(feed.samples).toEqual([]);
    expect(feed.version).toBe(0);
  });

  it("does not report an error after dispose", async () => {
    const d = deferred<SamplePage>();
    holder.backend = stubBackend({ getSamples: () => d.promise });
    const feed = new SampleFeed("t", "p");
    feed.dispose();
    d.reject({ kind: "network", message: "gone" });
    await wait(5);
    expect(feed.error).toBeNull();
  });

  it("keeps an error state, retries, and clears it on success", async () => {
    const fn = vi
      .fn<Backend["getSamples"]>()
      .mockRejectedValueOnce({ kind: "server", message: "boom" })
      .mockResolvedValueOnce(page(1, 3));
    holder.backend = stubBackend({ getSamples: fn });
    const feed = new SampleFeed("t", "p");
    await vi.waitFor(() => expect(feed.error).not.toBeNull());
    expect(feed.error?.kind).toBe("server");
    expect(feed.loading).toBe(false);
    expect(feed.samples).toEqual([]);
    feed.retry();
    expect(feed.loading).toBe(true);
    await vi.waitFor(() => expect(feed.loading).toBe(false));
    expect(feed.error).toBeNull();
    expect(feed.samples.map((s) => s.seq)).toEqual([1, 2, 3]);
    expect(fn).toHaveBeenLastCalledWith("t", "p", 0, 1000);
    feed.dispose();
  });

  it("recovers from an error with the next notify", async () => {
    const fn = vi
      .fn<Backend["getSamples"]>()
      .mockResolvedValueOnce(page(1, 2))
      .mockRejectedValueOnce({ kind: "network", message: "x" })
      .mockResolvedValue(page(3, 4));
    holder.backend = stubBackend({ getSamples: fn });
    const feed = new SampleFeed("t", "p");
    await vi.waitFor(() => expect(feed.loading).toBe(false));
    feed.notify(4);
    await vi.waitFor(() => expect(feed.error).not.toBeNull());
    feed.notify(4);
    await vi.waitFor(() => expect(feed.samples.map((s) => s.seq)).toEqual([1, 2, 3, 4]));
    expect(feed.error).toBeNull();
    feed.dispose();
  });

  it("fetches at most about three times per second and merges the notifications", async () => {
    const fn = vi.fn<Backend["getSamples"]>().mockImplementation(async (_t, _p, after) => (after === 0 ? page(1, 1) : page(after + 1, after + 1)));
    holder.backend = stubBackend({ getSamples: fn });
    const feed = new SampleFeed("t", "p");
    await vi.waitFor(() => expect(feed.loading).toBe(false));
    const base = fn.mock.calls.length;
    const start = performance.now();
    // 40 updates within 0.4 s, each one with a higher count
    for (let n = 2; n <= 41; n++) {
      feed.notify(n);
      await wait(10);
    }
    await wait(700);
    const elapsed = performance.now() - start;
    const calls = fn.mock.calls.length - base;
    expect(calls).toBeGreaterThanOrEqual(1);
    expect(calls).toBeLessThanOrEqual(Math.ceil(elapsed / 300) + 1);
    expect(calls).toBeLessThan(10);
    feed.dispose();
  });

  it("does not start a second fetch while one is running", async () => {
    const d = deferred<SamplePage>();
    const fn = vi.fn<Backend["getSamples"]>().mockReturnValueOnce(Promise.resolve(page(1, 1))).mockReturnValueOnce(d.promise).mockResolvedValue(page(3, 3));
    holder.backend = stubBackend({ getSamples: fn });
    const feed = new SampleFeed("t", "p");
    await vi.waitFor(() => expect(feed.loading).toBe(false));
    feed.notify(2);
    await vi.waitFor(() => expect(fn).toHaveBeenCalledTimes(2));
    feed.notify(3);
    feed.notify(3);
    await wait(50);
    expect(fn).toHaveBeenCalledTimes(2);
    d.resolve(page(2, 2));
    await vi.waitFor(() => expect(feed.samples.at(-1)?.seq).toBe(3));
    feed.dispose();
  });
});
