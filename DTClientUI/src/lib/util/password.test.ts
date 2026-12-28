import { describe, expect, it } from "vitest";
import { passwordArgument } from "./password";

describe("passwordArgument", () => {
  it("keeps the stored password when the field is empty", () => {
    expect(passwordArgument("", false)).toBeNull();
  });
  it("sends a typed password", () => {
    expect(passwordArgument("secret", false)).toBe("secret");
    expect(passwordArgument("secret", true)).toBe("secret");
  });
  it("removes only after an explicit choice", () => {
    expect(passwordArgument("", true)).toBe("");
  });
});
