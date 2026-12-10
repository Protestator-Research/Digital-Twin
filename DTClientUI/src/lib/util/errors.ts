import type { BackendError, BackendErrorKind } from "../api/types";

const KINDS: readonly BackendErrorKind[] = [
  "config",
  "not_connected",
  "unauthorized",
  "throttled",
  "network",
  "tls",
  "server",
  "invalid_response",
  "not_found",
  "storage",
  "internal",
];

export function isBackendError(e: unknown): e is BackendError {
  if (typeof e !== "object" || e === null) return false;
  const o = e as Record<string, unknown>;
  return typeof o.message === "string" && typeof o.kind === "string" && KINDS.includes(o.kind as BackendErrorKind);
}

/** Turns anything that was thrown or rejected into a BackendError. */
export function toBackendError(e: unknown): BackendError {
  if (isBackendError(e)) return { kind: e.kind, message: e.message };
  if (typeof e === "string") return { kind: "internal", message: e };
  if (e instanceof Error) return { kind: "internal", message: e.message };
  if (typeof e === "object" && e !== null && typeof (e as { message?: unknown }).message === "string") {
    return { kind: "internal", message: (e as { message: string }).message };
  }
  return { kind: "internal", message: "Unknown error" };
}

const TITLES: Record<BackendErrorKind, string> = {
  config: "Check the settings",
  not_connected: "Not connected",
  unauthorized: "Login failed",
  throttled: "Server is busy",
  network: "Server not reachable",
  tls: "Secure connection failed",
  server: "Server error",
  invalid_response: "Unexpected server answer",
  not_found: "Not found",
  storage: "Could not store the settings",
  internal: "Internal error",
};

const HINTS: Record<BackendErrorKind, string> = {
  config: "Check the settings and try again.",
  not_connected: "Connect first, then try again.",
  unauthorized: "Check the user name and password in Settings.",
  throttled: "The server limits requests. Wait a moment and try again.",
  network: "Check the address in Settings and your network.",
  tls: "Check the certificate and the CA file in Settings.",
  server: "The server reported a problem. Try again later.",
  invalid_response: "The server answered in a format this client does not know.",
  not_found: "The item no longer exists. Refresh the project list.",
  storage: "Passwords are kept only until the app closes.",
  internal: "This is a bug in the client. Please report it.",
};

export function errorTitle(kind: BackendErrorKind): string {
  return TITLES[kind];
}

export function errorHint(kind: BackendErrorKind): string {
  return HINTS[kind];
}

/** One sentence for a message list: title, then detail from the core. */
export function errorText(err: BackendError): string {
  const detail = err.message.trim();
  return detail ? `${TITLES[err.kind]}: ${detail}` : TITLES[err.kind];
}
