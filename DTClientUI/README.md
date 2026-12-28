# DTClientUI (Digital Twin Client, Tauri)

Desktop client for Digital Twins, independent of the C++ code (`DTClient`, Qt). Tauri 2 shell (`src-tauri/`), Rust logic
without UI dependencies (`core/`, crate `dtclient-core`) and a Svelte 5 frontend (`src/`). The design is described in
`Markdownfiles/Plan_DTClient_UI.md`.

## Where the data comes from

- Projects and twins: REST from the SysML v2 server (login, projects, twins). The twins of all projects are loaded.
- Variables: only from MQTT at the DT server. Opening a twin subscribes to `<TwinName>/#` and announces the twin with
  `connectToTwin`; the variable tree is built from the topics and payloads that arrive. Nothing is read from the model
  over REST.
- The frontend has no network access. It talks to the core only through the commands in `src/lib/api/tauri.ts`.

## Prerequisites

- Node.js 22.12 or newer (24 recommended) and a Rust toolchain (the workspace is developed with 1.100.1, which CI pins), on every system.
- Linux: the Tauri 2 build dependencies, for Debian/Ubuntu `build-essential libwebkit2gtk-4.1-dev libgtk-3-dev
  libxdo-dev libssl-dev libayatana-appindicator3-dev librsvg2-dev`. To keep passwords the system needs a Secret Service
  (GNOME Keyring, KWallet); without one they are kept in memory only.
- Windows: Microsoft C++ Build Tools (MSVC) and the WebView2 runtime (part of Windows 11). No NASM is needed.
- macOS: Xcode command line tools.

## Development

```
npm ci
npm run tauri dev      # window with the real core
npm run dev            # the UI alone in a browser (http://localhost:1420) on a demo backend, no server needed
```

## Test and build

```
npm run check
npm test
npm run build                                   # frontend only
cargo test -p dtclient-core                     # the logic crate; needs no WebKitGTK
cargo test -p dtclient-ui                       # command tests of the shell on Tauri's mock runtime; on Linux these
                                                # need the WebKitGTK development packages (see Prerequisites)
cargo clippy -p dtclient-core --all-targets -- -D warnings
npm run tauri build                             # installers for the current system, under target/release/bundle/
npm run tauri build -- --no-bundle              # binary only
```

CI (`.gitlab-ci.yml`, job `test_DTClientUI`) runs only the tests and clippy of the core crate, not `cargo test -p dtclient-ui`.

Bundle targets: deb, rpm and AppImage on Linux, NSIS on Windows, dmg and app on macOS. A bundle can only be built on
its own system. On Linux the bundler downloads a GStreamer plugin from GitHub (the AppImage bundler downloads tools as well), so it
needs network access. `src-tauri/icons/` holds a generated placeholder icon; replace it with `npx tauri icon <square.png>`.
The installers are not signed.

`npm run tauri dev` does not apply the content security policy of `tauri.conf.json`, so a CSP problem only shows in a built app (`npm run tauri build`, also with `--debug`).

## Settings and passwords

The settings are in `settings.json` in the app's configuration directory (identifier `com.protestator-research.dtclient`):
`~/.config/com.protestator-research.dtclient/` on Linux, `%APPDATA%\com.protestator-research.dtclient\` on Windows,
`~/Library/Application Support/com.protestator-research.dtclient/` on macOS. The passwords are not in that file. They are
in the system keychain (Secret Service, Credential Manager, Keychain) under the service name
`com.protestator-research.dtclient`. If the keychain cannot be used, they are kept in memory until the program ends, and
the settings dialog says so.

| Setting | Default | Meaning |
|---|---|---|
| REST base URL | `http://localhost:8080/` | SysML v2 server |
| REST user, password | empty | login at the SysML v2 server |
| MQTT host, port | `localhost`, `1883` | broker of the DT server |
| MQTT protocol | 3.1.1 | 3.1.1 or 5 |
| MQTT uses REST login | on | MQTT logs in with the REST user and password; otherwise MQTT user and password |
| MQTT TLS | off | TLS for MQTT |
| CA file | empty | PEM/CRT/CER file to trust; empty uses the root certificates of the operating system |

The colour scheme is not part of `settings.json`. The sun/moon button in the top bar switches between light and dark,
and "Appearance" in the settings dialog offers System (default, follows the operating system), Light and Dark. The
choice applies immediately and is kept in the browser storage of the window (`localStorage`, key `dtclient.theme`).

Settings apply at the next connect. Two running instances share one settings file; the last save wins. On exit the client disconnects (waiting at most 2 seconds), so the broker sees a clean DISCONNECT. A reload of the page drops the open twins.

## Chart: time range and export

Under the chart of a variable sits a time range bar: an overview of the whole history (at most 10 000 samples) with a
window on it. Drag the middle to move the window, drag the left or right handle to change its start or end, click next
to the window to centre it there, double-click (or the "All" button, or `Esc`) to show everything again. The handles
and the middle are keyboard accessible: arrow keys move by 2 % of the history (10 % with Shift), `Home` and `End` jump
to the start or end. In the chart itself the mouse wheel zooms around the cursor, dragging selects a time range and a double-click shows
everything again.
While the window touches the right edge it follows new values with the same width; a window further back stays where it
is. The y axis fits the visible part.

"Export" above the chart saves what is visible, either as an image (PNG, with the variable name and the time range as
title) or as data (CSV: `time_utc,time_ms,<variable>`, one row per sample in the visible range, UTF-8 with BOM, CRLF line
ends). The file dialog is opened by the Rust side (`save_export`); the user interface never chooses the path. In the
browser with the demo backend the file is downloaded instead.

## What the DT server must provide

Linked (derived) variables only update in the client if the DT server publishes them. That is
`run.twin.publish_derived_values` of the Rust server (default `true`, see `DTServerRust/README.md`). With `false` the
client shows only the values that devices publish themselves, plus function payloads.

## Limits that follow from "MQTT only"

- No kind (attribute, part, ...) and no units: MQTT carries only topics and payloads. The type shown is derived from the
  payload.
- The history starts when the twin is opened. Earlier values are not loaded.
- Opening a twin (`connectToTwin`) makes a server with the S2 change (`run.twin.reload_on_connect`, off by default) publish the twin's current state again to every subscriber, with the time of that republication as `time_point`, without loading the twin again unless its commit changed. An older server, or one with `reload_on_connect` on, loads the twin again: its values go back to the initial values and the functions registered at run time are gone.
- Twins with the same name share their topics (`<TwinName>/#`). Their values mix; the subscription is dropped only when
  the last twin of that name is closed.
- A twin that is not in the last project list cannot be opened; a twin name that cannot be used as a topic is refused
  with the reason.
- Memory bounds per twin (`core/src/tree.rs`): at most 20 000 nodes, 16 topic levels and 512 bytes per topic below the
  twin name. A node keeps up to 10 000 samples (`DEFAULT_HISTORY_CAPACITY`); with many nodes this shrinks to the budget of
  2 000 000 retained samples per twin divided by the number of nodes, but not below 100 per node. Besides the count,
  the bytes of the retained samples of a twin are limited to 256 MiB (`MAX_SAMPLE_BYTES_PER_TWIN`). With large values a
  variable can therefore keep fewer samples than the numbers above suggest, down to a single one (its newest). Older
  samples are always dropped first.
- Size of one sample: a text value is cut at 4096 bytes. The texts of all parameters of one function call share a pool
  of 8192 bytes (`MAX_SAMPLE_TEXT_BYTES`); later parameters are cut to what is left of it.
- A function payload with more than 64 parameters, or with a parameter name longer than 256 bytes, is valid for the
  server but is shown by this client as an invalid message.
- Incoming MQTT messages wait in a queue between the connection and the model, limited to 16 MiB and 100 000 messages
  (`MqttTimings` in `core/src/mqtt.rs`). Messages beyond that are dropped and counted. The affected twins show them as
  invalid messages with the text "N messages were dropped because the client could not keep up." The largest MQTT
  packet the client accepts is 1 MiB.

## Not yet possible (the Qt client can)

- Upload of Markdown/SysML files to a project.
- Creating projects and twins.
