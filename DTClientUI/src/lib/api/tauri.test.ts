import { beforeEach, describe, expect, it, vi } from "vitest";

const { invoke, FakeChannel } = vi.hoisted(() => {
  class FakeChannel<T> {
    onmessage: (m: T) => void = () => {};
  }
  return { invoke: vi.fn(), FakeChannel };
});
vi.mock("@tauri-apps/api/core", () => ({ invoke, Channel: FakeChannel }));

import { createTauriBackend } from "./tauri";

beforeEach(() => invoke.mockReset());

describe("tauri backend", () => {
  it("calls the commands with the agreed names and arguments", async () => {
    invoke.mockResolvedValue(null);
    const b = createTauriBackend();
    await b.openTwin("p", "t");
    expect(invoke).toHaveBeenLastCalledWith("open_twin", { projectId: "p", twinId: "t" });
    await b.getSamples("t", "a/b", 5, 100);
    expect(invoke).toHaveBeenLastCalledWith("get_samples", { twinId: "t", path: "a/b", afterSeq: 5, limit: 100 });
    await b.saveSettings({} as never, null, "x");
    expect(invoke).toHaveBeenLastCalledWith("save_settings", { settings: {}, restPassword: null, mqttPassword: "x" });
    await b.closeTwin("t");
    expect(invoke).toHaveBeenLastCalledWith("close_twin", { twinId: "t" });
    await b.pickCaFile();
    expect(invoke).toHaveBeenLastCalledWith("pick_ca_file", undefined);
  });

  it("calls invoke with exactly the agreed command and arguments for every method", async () => {
    invoke.mockResolvedValue(7);
    const b = createTauriBackend();
    const settings = { restBaseUrl: "u" } as never;
    const cases: [string, Record<string, unknown> | undefined, () => Promise<unknown>][] = [
      ["get_settings", undefined, () => b.getSettings()],
      ["save_settings", { settings, restPassword: "a", mqttPassword: null }, () => b.saveSettings(settings, "a", null)],
      ["connect", undefined, () => b.connect()],
      ["disconnect", undefined, () => b.disconnect()],
      ["get_status", undefined, () => b.getStatus()],
      ["list_projects", undefined, () => b.listProjects()],
      ["open_twin", { projectId: "p", twinId: "t" }, () => b.openTwin("p", "t")],
      ["close_twin", { twinId: "t" }, () => b.closeTwin("t")],
      ["get_twin", { twinId: "t" }, () => b.getTwin("t")],
      ["get_samples", { twinId: "t", path: "a/b", afterSeq: 3, limit: 9 }, () => b.getSamples("t", "a/b", 3, 9)],
      ["pick_ca_file", undefined, () => b.pickCaFile()],
      [
        "save_export",
        { suggestedName: "a.csv", kind: "csv", contents: [1, 2, 255] },
        () => b.saveExport("a.csv", "csv", new Uint8Array([1, 2, 255])),
      ],
    ];
    for (const [command, args, run] of cases) {
      invoke.mockClear();
      await run();
      expect(invoke).toHaveBeenCalledTimes(1);
      expect(invoke.mock.calls[0]).toEqual(args === undefined ? [command, undefined] : [command, args]);
      expect(invoke.mock.calls[0]).toHaveLength(2);
    }

    invoke.mockClear();
    const off = await b.subscribe(() => {});
    expect(invoke).toHaveBeenCalledTimes(1);
    const [cmd, args] = invoke.mock.calls[0] as [string, Record<string, unknown>];
    expect(cmd).toBe("subscribe");
    expect(Object.keys(args)).toEqual(["channel"]);
    expect(args.channel).toBeInstanceOf(FakeChannel);
    invoke.mockClear();
    off();
    expect(invoke.mock.calls).toEqual([["unsubscribe", { id: 7 }]]);
  });

  it("rejects an export over 32 MiB without calling the backend", async () => {
    const b = createTauriBackend();
    await expect(b.saveExport("a.csv", "csv", new Uint8Array(32 * 1024 * 1024 + 1))).rejects.toMatchObject({ kind: "internal" });
    expect(invoke).not.toHaveBeenCalled();
    invoke.mockResolvedValueOnce(null);
    await b.saveExport("a.csv", "csv", new Uint8Array(32 * 1024 * 1024));
    expect(invoke).toHaveBeenCalledTimes(1);
  });

  it("normalises rejections", async () => {
    const b = createTauriBackend();
    invoke.mockRejectedValueOnce({ kind: "tls", message: "bad cert" });
    await expect(b.connect()).rejects.toEqual({ kind: "tls", message: "bad cert" });
    invoke.mockRejectedValueOnce("plain text");
    await expect(b.connect()).rejects.toEqual({ kind: "internal", message: "plain text" });
    invoke.mockRejectedValueOnce(new Error("oops"));
    await expect(b.disconnect()).rejects.toEqual({ kind: "internal", message: "oops" });
  });

  it("subscribes with a channel and unsubscribes by id", async () => {
    invoke.mockResolvedValueOnce(7);
    const b = createTauriBackend();
    const seen: unknown[] = [];
    const off = await b.subscribe((e) => seen.push(e));
    const [cmd, args] = invoke.mock.calls[0] as [string, { channel: { onmessage: (m: unknown) => void } }];
    expect(cmd).toBe("subscribe");
    args.channel.onmessage({ type: "x" });
    expect(seen).toEqual([{ type: "x" }]);
    invoke.mockResolvedValueOnce(undefined);
    off();
    expect(invoke).toHaveBeenLastCalledWith("unsubscribe", { id: 7 });
  });
});
