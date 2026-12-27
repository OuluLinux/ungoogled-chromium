# Maintenance server

Loopback-only TCP server that lets the browser owner's own local tooling
inspect rendered page HTML and drive simple automation (navigate, click,
mouse, keyboard) in their private Chromium fork.

- Default listen address: **127.0.0.1:9223** (loopback only by construction;
  there is deliberately no option to bind a non-loopback address).
- Default auth token: **`"123"`**, presented as the first message of every
  connection.
- Status: **additive and unwired**. This component compiles as its own
  `source_set`; nothing references it yet. See "Deferred wiring plan" below
  for where the fork owner hooks it up after the current build finishes.

## Why this is not DevTools / CDP

Detection avoidance is the primary design goal:

- **No CDP.** Nothing here goes through `content/browser/devtools/`, so none
  of the DevTools fingerprints apply (no `Runtime.enable` side effects, no
  debugger attachment state, no console taps).
- **No injected globals.** DOM reads run through
  `RenderFrameHost::ExecuteJavaScriptInIsolatedWorld()` in a dedicated
  isolated world (`ISOLATED_WORLD_ID_CONTENT_END`). Page scripts cannot
  enumerate another world's globals, nothing is attached to `window`, and no
  persistent state is left behind (every script is a pure IIFE expression).
- **Real input pipeline.** Clicks/keys are synthesized as ordinary
  `blink::WebMouseEvent` / `input::NativeWebKeyboardEvent` objects injected
  via `RenderWidgetHost::ForwardMouseEvent()` / `ForwardKeyboardEvent()` --
  the same entry point the platform view layer uses for hardware events. The
  renderer sees normal trusted input through the full InputRouter pipeline;
  no synthetic-event flags, no special dispositions.
- **No console output.** The isolated-world evaluation path produces no log
  lines.

Known trade-off: browser-level page zoom (Ctrl+=) is NOT folded into the
coordinate conversion because this tree exposes no public accessor for it.
Viewport pinch/zoom scale IS handled (visualViewport.scale, mirroring what
CDP's `InputHandler::ScaleFactor()` does). See "Known limitations".

## Files

| File | Role |
|---|---|
| `maintenance_config.h` | `MaintenanceConfig` (port/token) + future switch-wiring notes |
| `maintenance_server.h/.cc` | `net::TCPServerSocket` listener, accept loop, session lifetime |
| `maintenance_session.h/.cc` | Per-connection state machine, JSON-lines framing, auth, I/O caps |
| `maintenance_controller.h/.cc` | Tab registry + all command implementations + HTML subscriptions |
| `maintenance_dom_agent.h/.cc` | Isolated-world JS evaluation + the three JS expressions |
| `maintenance_input.h/.cc` | Event synthesis (mouse sequences, typed text, special keys) |

Threading: everything runs on the UI thread. Socket callbacks complete on
the creating sequence; all async hops back go through `base::WeakPtr`.
`MaintenanceServer` declares `controller_` before `sessions_` so sessions are
always destroyed first (reverse declaration order).

## Protocol

Newline-delimited JSON over TCP. One JSON object per line, both directions.
Every request may carry an integer `"req"` field that is echoed back in the
reply (defaults: `0` for commands, `1` for auth if absent).

### Connection lifecycle

1. Client connects to `127.0.0.1:<port>`.
2. First inbound line MUST be:
   ```json
   {"cmd":"auth","token":"123","req":1}
   ```
   Reply: `{"req":1,"ok":true}`. Anything else closes the connection
   immediately.
3. After auth, commands are answered exactly once each. Malformed JSON or
   unknown commands produce an error reply but keep the connection alive.
4. Unsolicited events (HTML subscription pushes) may arrive at any time while
   active.

Limits enforced server-side: max 8 concurrent sessions (excess connections
are accepted only to be closed), 1 MiB cap per inbound line, 64 MiB cap per
outbound payload (oversized payloads are dropped with a log message).

### Commands

All take `"tab"` (integer id from `list_tabs`) unless noted.

| Command | Extra fields | Reply on success |
|---|---|---|
| `list_tabs` | – | `{"tabs":[{"id":1,"url":"...","title":"..."},...]}` |
| `read_html` | – | `{"url","title","html"}` (live rendered DOM: doctype + documentElement.outerHTML) |
| `navigate` | `url` | `{"ok":true}` (navigation started; default link transition) |
| `click_selector` | `selector` (CSS) | `{"x","y"}` widget-space coords clicked; element is scrolled into view first |
| `click_at` | `x`,`y` (viewport CSS px), optional `button` (`left`/`middle`/`right`, default left), optional `click_count` | `{"ok":true}` |
| `mouse` | `x`,`y`, `type` (`move`/`down`/`up`/`dblclick`), optional `button`, `click_count` | `{"ok":true}` |
| `type_text` | `text` (UTF-8, max 8 KiB) | `{"ok":true}` (RawKeyDown+Char+KeyUp triplet per char) |
| `press_key` | `name` (see below) | `{"ok":true}` |
| `subscribe_html` | optional `interval_ms` (clamped 100..60000, default 750) | `{"ok":true}`; fires one immediate snapshot then a push per change |
| `unsubscribe_html` | – | `{"ok":true}` (idempotent) |

Coordinate semantics for `click_at` / `mouse`: `(x, y)` are viewport CSS
pixels (same space as `getBoundingClientRect()`); the maintenance server multiplies by
`visualViewport.scale` internally to get widget space.

`press_key` names: `enter`, `tab`, `escape` (or `esc`), `backspace`,
`delete` (or `del`), `arrowup`, `arrowdown`, `arrowleft`, `arrowright`,
`home`, `end`, `pageup` (or `pgup`), `pagedown` (or `pgdn`). Case-insensitive.
Each press sends RawKeyDown+KeyUp with correct Windows VK, DOM code and DOM
key values (US layout).

### Events (server pushes)

HTML change events look like commands:

```json
{"ev":"html","tab":1,"url":"...","title":"...","html":"<!DOCTYPE html>..."}
```

They carry no `req`/`ok` fields; clients distinguish them by the presence of
`ev`. A tab's HTML is compared against the last serialized snapshot; events
are only pushed when the serialization actually changed. Subscriptions are
one per tab (re-subscribing replaces) and die automatically when the owning
session disconnects or the tab leaves every window.

### Error replies

```json
{"req":3,"ok":false,"error":"unknown tab id"}
```

Common errors: `missing 'cmd'`, `malformed JSON (expected an object per
line)`, `unknown command '<name>'`, `unknown tab id`, `invalid url`,
`frame not ready`, `tab closed`, `tab has no live widget`, `selector not
found`, `selector too long`, `text too long`, `unsupported key name ...`.

## Architecture notes (verified against this tree)

- **Socket layer**: `net::TCPServerSocket` + `net::StreamSocket`
  (`net/socket/tcp_server_socket.h`). `base::TCPEndPointServerSocket` does
  NOT exist in this checkout (no `base/socket/tcp_endpoint_server_socket.h`),
  so net's stack is used instead. TCPServerSocket operations complete on the
  sequence that created them -- hence single-sequence (UI thread) ownership.
  Writes carry a `NET_TRAFFIC_ANNOTATION` (`DefineNetworkTrafficAnnotation`
  block in `maintenance_session.cc`) as required by `StreamSocket::Write()`.
- **DOM mechanism**:
  `content::RenderFrameHost::ExecuteJavaScriptInIsolatedWorld(
  const std::u16string&, base::OnceCallback<void(base::Value)>, int32_t)`
  (`content/public/browser/render_frame_host.h` L653). Public API, works on
  any committed frame regardless of scheme, asynchronous result as
  `base::Value`, isolated world keeps our execution invisible to page
  scripts. Plain `ExecuteJavaScript()` was rejected because it CHECKs
  `CanExecuteJavaScript()` and only allows chrome:// / devtools:// URLs.
  World id: `content::ISOLATED_WORLD_ID_CONTENT_END` (= 1), the first
  embedder-usable id. If other embedder features later need isolated worlds,
  pick a different slot below `ISOLATED_WORLD_ID_CONTENT_END..MAX`.
- **Input dispatch**: `RenderWidgetHostImpl::ForwardMouseEvent()` ->
  `InputRouter::SendMouseEvent()` etc. (`content/browser/renderer_host/
  render_widget_host_impl.cc`). Keyboard: `input::NativeWebKeyboardEvent`
  (`components/input/native_web_keyboard_event.h`). Button-modifier bits are
  maintained with `WebMouseEvent::UpdateEventModifiersToMatchButton()`.
- **Tab tracking**: the classic `BrowserList` observer pattern is gone in
  this tree. Browsers are enumerated through `GlobalBrowserCollection`
  (GlobalFeature replacing BrowserList) with `BrowserCollectionObserver` for
  window create/close; tabs via the global-namespace `TabStripModel`
  (`chrome/browser/ui/tabs/`) through
  `BrowserWindowInterface::GetTabStripModel()`. The registry is re-scanned
  lazily ("SyncRegistry") at command start and on window create/close; ids
  are monotonic ints backed by `base::WeakPtr<WebContents>` and retired when
  their WebContents dies or leaves every strip. Cost is an O(tabs) scan per
  command -- negligible for desktop tab counts.
- **Weak pointers**: this tree removed `base::SupportsWeakPtr`; classes own
  their `base::WeakPtrFactory` and expose `GetWeakPtr()` (see
  `MaintenanceSession::GetWeakPtr()`).
- **Values API**: this tree has standalone `base::DictValue` /
  `base::ListValue` classes (there are no `Value::Dict` / `Value::List`
  nested aliases anymore); `base::WriteJson()` takes a `ValueView` and
  accepts them directly. `base::JSONReader::Read(str, options)` returns
  `std::optional<Value>`.
- **Keyboard synthesis is platform-neutral** (OuluLinux Linux port): synthetic
  events carry `dom_code`/`dom_key`/text only; the native-code fields stay at
  their default zero. DOM `code`/`key` derive from those enums, so typing and
  special keys behave identically across platforms; only consumers of the
  legacy numeric `keyCode` would notice a difference.
- **Session lifetime**: handlers never delete `|this|` mid-callback. They
  return `false` to REQUEST a close; the actual `Close()` (which removes the
  session from the server and deletes it) runs terminally at the end of
  `OnReadComplete()` / `OnWriteComplete()`.

## Deferred wiring plan

The maintenance server must be started AFTER Chrome startup features are initialized
(`MaintenanceController` observes `GlobalBrowserCollection::GetInstance()`, which
CHECK-fails before initialization). Insertion point (realized by `wire-maintenance.patch`):
`ChromeBrowserMainParts::PostProfileInit(Profile*, bool is_initial_profile)`
in `chrome/browser/chrome_browser_main.{h,cc}` — Chromium 160 moved the
main-parts files there and gave the hook a profile argument; the server
starts once on the initial profile.

The shipped `patches/wire-maintenance.patch` performs exactly these steps
against the pristine 160.0.8195.44 snapshot:

1. `chrome/common/chrome_switches.h/.cc`: add
   `kMaintenancePort[] = "maintenance-port"` and
   `kMaintenanceToken[] = "maintenance-token"`.
2. In `ChromeBrowserMainParts::PostProfileInit()` (or equivalent late hook):
   build a `MaintenanceConfig` from the switches (falling back to the
   defaults port 9223 / token "123"), construct a `MaintenanceServer`, call
   `Start()`, and keep it alive for the browser lifetime (e.g. a member of
   the main parts, or owned by the profile's KeyedService).
3. Add `"//chrome/browser/maintenance"` to the `deps` of whatever target
   performs that wiring, plus the switch definitions to wherever the browser
   target already lists its sources.
4. No DEPS, GN arg, or existing-file behavior changes are required beyond
   these additive steps; the component is inert until constructed.

Example wiring sketch (not compiled anywhere yet):

```cpp
#include "chrome/browser/maintenance/maintenance_config.h"
#include "chrome/browser/maintenance/maintenance_server.h"

auto config = std::make_unique<chrome::maintenance::MaintenanceConfig>();
const auto& cmd = *base::CommandLine::ForCurrentProcess();
if (cmd.HasSwitch(switches::kMaintenancePort)) {
  base::StringToInt(cmd.GetSwitchValueASCII(switches::kMaintenancePort),
                    &config->port);
}
if (cmd.HasSwitch(switches::kMaintenanceToken)) {
  config->token = cmd.GetSwitchValueASCII(switches::kMaintenanceToken);
}
maintenance_server_ =
    std::make_unique<chrome::maintenance::MaintenanceServer>(std::move(*config));
maintenance_server_->Start();  // false => logged; maintenance server stays off
```

## Client

`tools/maintenance/pb_client.py` (outside the repo tree) is a stdlib-only
Python 3 CLI implementing the whole protocol:

```
python pb_client.py [--host 127.0.0.1] [--port 9223] [--token 123] <command> [args]

commands: list-tabs | read-html TAB | navigate TAB URL |
          click-selector TAB SELECTOR | click-at TAB X Y [--button B] |
          mouse TAB X Y TYPE [--button B] [--click-count N] |
          type-text TAB TEXT | press-key TAB NAME |
          subscribe TAB [--interval MS] | unsubscribe TAB
```

It authenticates automatically, prints replies as pretty JSON, and streams
subscription events until Ctrl-C.

## Security notes

- Bound to 127.0.0.1 exclusively -- unreachable from the network by
  construction.
- The token is a coarse gate against other LOCAL processes, not a
  cryptographic boundary (plain equality compare; loopback assumed trusted-ish
  at the process level). Anyone who can run code as you can connect.
- The maintenance server can read the full rendered DOM of any open tab and synthesize
  input into it -- treat the token like any other local secret and change it
  from the default if needed.
- Inbound size caps (1 MiB/line, 8 sessions) bound trivial abuse; outbound
  is capped at 64 MiB per payload (dropped, not truncated).

## Known limitations / phase-2 ideas

- Browser-level page zoom (Ctrl+=) is not included in coordinate scaling (no
  public accessor); clicks may land off-target on pages with browser zoom !=
  100% combined with visualViewport scale != 1.
- Mouse coordinates are viewport-relative; there is no scroll-offset support
  beyond `click_selector`'s scroll-into-view. Phase 2 could add absolute
  document coordinates.
- HTML subscriptions poll (serialize outerHTML on a timer) rather than using
  MutationObserver records. Simpler and scheme-independent, but pushes the
  full document on every change; a diff/event mode is a natural phase-2
  extension.
- No focus management: input goes to whatever currently has focus. A
  phase-2 "activate tab" could call the tab strip activation API.
- Only the main frame is touched by DOM reads; OOIF/subframes are ignored.
## Linux port notes (OuluLinux fork)

This component was originally developed on Windows and ported to Linux for
the OuluLinux fork. All wire-protocol behavior is unchanged; the port affected
input synthesis only:

- `maintenance_input.cc` no longer carries a Windows VK code table. Synthetic
  keyboard events populate `dom_code`, `dom_key` and the text field exclusively;
  `windows_key_code`/`native_key_code` stay at their default zero. DOM
  `KeyboardEvent.code`/`.key` on the page side derive from `dom_code`/`dom_key`,
  so typing and special keys work identically; only consumers of the legacy
  numeric `keyCode` (Windows IME heuristics, some site sniffs) would see a
  difference, and none is expected in maintenance traffic.
- Everything else (TCP loopback server, auth handshake, JSON-lines protocol,
  DOM agent isolated-world execution, mouse synthesis) is platform-neutral
  Chromium API surface.
