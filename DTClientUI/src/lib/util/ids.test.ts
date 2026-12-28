import { describe, expect, it } from "vitest";
import { safeId, uniqueKeys } from "./ids";

describe("safeId", () => {
  it("keeps letters, digits and dashes", () => {
    expect(safeId("abc-12")).toBe("abc-12");
  });
  it("escapes everything else, so any path gives a valid id", () => {
    const id = safeId("Line/My Motor/Ünit_1:\"x\"");
    expect(id).toMatch(/^[A-Za-z0-9_-]+$/);
    expect(id).not.toMatch(/[ /:"]/);
  });
  it("is injective", () => {
    expect(safeId("a_b")).not.toBe(safeId("a b"));
    expect(safeId("a/b")).not.toBe(safeId("a_2f_b"));
  });
});

describe("uniqueKeys", () => {
  it("numbers repeated keys", () => {
    expect(uniqueKeys(["a", "b", "a", "a"])).toEqual(["a", "b", "a#1", "a#2"]);
  });
});
