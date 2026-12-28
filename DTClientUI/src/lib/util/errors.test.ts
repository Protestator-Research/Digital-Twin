import { describe, expect, it } from "vitest";
import { errorHint, errorText, errorTitle, isBackendError, toBackendError } from "./errors";

describe("toBackendError", () => {
  it("keeps BackendError objects", () => {
    expect(toBackendError({ kind: "unauthorized", message: "no" })).toEqual({ kind: "unauthorized", message: "no" });
  });
  it("turns strings and Errors into internal errors", () => {
    expect(toBackendError("boom")).toEqual({ kind: "internal", message: "boom" });
    expect(toBackendError(new Error("bad"))).toEqual({ kind: "internal", message: "bad" });
  });
  it("handles unknown shapes", () => {
    expect(toBackendError({ kind: "weird", message: "x" })).toEqual({ kind: "internal", message: "x" });
    expect(toBackendError(null)).toEqual({ kind: "internal", message: "Unknown error" });
    expect(toBackendError(42).kind).toBe("internal");
  });
  it("recognises backend errors", () => {
    expect(isBackendError({ kind: "tls", message: "" })).toBe(true);
    expect(isBackendError({ kind: "tls" })).toBe(false);
  });
});

describe("texts", () => {
  it("has a title and a hint for every kind", () => {
    for (const k of ["config", "not_connected", "unauthorized", "throttled", "network", "tls", "server", "invalid_response", "not_found", "storage", "internal"] as const) {
      expect(errorTitle(k).length).toBeGreaterThan(0);
      expect(errorHint(k).length).toBeGreaterThan(0);
    }
  });
  it("joins title and detail", () => {
    expect(errorText({ kind: "network", message: "timeout" })).toBe("Server not reachable: timeout");
    expect(errorText({ kind: "network", message: " " })).toBe("Server not reachable");
  });
});
