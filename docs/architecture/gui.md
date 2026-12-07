# CiAYN Audio - Desktop GUI (v1: Milestone 14, v2 live controls: Milestone 16, user presets: Milestone 17, fail-closed routing: Milestone 19)

## Purpose

`ciayn-audio-gui` is a Qt 6 / QML desktop front end for the system-wide
routing of [system-routing.md](system-routing.md). It shows:

- the routing state;
- the selected output;
- the audio engine figures;
- the five effects of the selected preset.

It controls routing as follows:

- enable, stop, global bypass and preset choice;
- it never starts routing by itself;
- it never makes routing persistent or adds autostart;
- it never changes the default output device.

Closing the window leaves routing as it is. Only **Stop routing** stops it.

In v1 the effect pages were **read-only**. Since M16 they control the
running engine live through the runtime-control API of
[runtime-control.md](runtime-control.md); see
[GUI v2: live controls](#gui-v2-live-controls-milestone-16) below. While
routing is off they still show the selected preset's values, read-only.
There are no fake sliders: every value shown comes from the engine or from
the real effect chain.

## Architecture

```
QML (Main.qml, pages/, components/, Theme.qml)
  │  Q_PROPERTY / signals / slots (QML_SINGLETON, no context properties)
  ▼
CiaynController ── AppSettings (QSettings: GUI preferences only)
  │  QProcess, argument lists, never a shell
  ├─► tools/ciayn-routing  status --json | enable | disable | bypass on|off | restart
  └─► tools/ciayn-routing  preset-info → bin/ciayn-preset-info (offline EffectChain)
```

### `ciayn-routing` is the only control path
The GUI duplicates none of the routing logic. These all stay in one tested
place:
- the transient systemd unit;
- the single-instance checks;
- bypass metadata;
- leftover detection.

The GUI tells PipeWire states apart by exit code. Exit codes 0, 1 and 3 all
print JSON, so the GUI parses each of them:

| Exit code | Meaning |
|---|---|
| 0 | healthy |
| 1 | issues |
| 3 | PipeWire unavailable |

### `ciayn-preset-info` (new, always built, no Qt)
- It builds an offline `EffectChain` with the same `apply_preset()` as
  `ciayn-audio` and prepares it at the current sample rate.
- It prints the actual configuration as JSON:
  - EQ bands, plus the magnitude response computed from the real FIR
    coefficients;
  - clarity band edges and effective boosts;
  - surround all-pass break frequencies;
  - reverb pre-delay and memory;
  - limiter ceiling and lookahead;
  - every latency.
- It never talks to the running process.

### Status data from the live graph
`ciayn-routing status --json` reports:

| Field | Source |
|---|---|
| Sample rate | CiAYN's negotiated format if it carries a rate, otherwise the graph clock. CiAYN runs at the graph clock, so in practice the source is `graph-clock`. |
| Graph quantum | The graph |
| Reported DSP latency | `SPA_PARAM_ProcessLatency` on `ciayn-audio-output`. Published only after the chain is prepared, i.e. once audio has flowed. Until then the GUI shows the expected latency from `preset-info` and labels it "expected". |
| Running preset (`running_preset`) | The engine's own preset identity from its control socket (`get_status`): the factory name, `custom:<id>` for a saved user preset, or `unsaved` for a modified configuration. Live loads (`ciayn-ctl preset`, the GUI) are therefore reflected without an engine restart (fixed in 1.0.0; before, the startup argument was reported). `running_preset_source` is `engine`. If the control socket cannot be reached, the process's `--preset` argument is reported instead, with source `command-line`. The process is found through the owning PipeWire client (node `client.id` → client `application.process.id`). All of these are null when the engine is not running. |
| Startup preset (`startup_preset`) | The process's `--preset` argument, i.e. what the engine started with |
| `preset_modified` | From the engine: the live configuration differs from the loaded preset |
| Outputs | All `Audio/Sink` devices except CiAYN, plus the current default |
| CiAYN's target | `ciayn_output_to` |

## Controller (`apps/gui/src/`)

### Source files

| File | Role |
|---|---|
| `helper_process.{h,cpp}` | One QProcess per run with a timeout. Outcomes: Finished, FailedToStart, Crashed, TimedOut. Refuses to start while busy. |
| `status_parser.{h,cpp}` | Strict JSON parsing (requires `running`). When not running, it ignores stale latency and preset values. |
| `ciayn_controller.{h,cpp}` | State, polling, commands, preset handling, activity log |
| `app_settings.{h,cpp}` | QSettings wrapper. Deliberately **not default-constructible** (see below). |

### Routing states

| State | Meaning |
|---|---|
| Unknown | No status yet, or PipeWire unavailable |
| Off | Routing is stopped |
| Active | Routing is running |
| Bypassed | Running, with the global bypass on |
| Starting / Stopping / Restarting | Shown while a command runs |
| Error | The status could not be read |

### Polling
- A status request runs every 1.5 s, with an 8 s timeout.
- **Status requests never overlap.** A refresh requested while one runs is
  queued once.
- Commands use a separate process slot with a 25 s timeout. Only one
  command runs at a time; a second is refused with a message.
- After each command, a status refresh follows.

### Failures
These all surface as a dismissable error banner and an activity-log entry:
- a non-zero exit, together with the helper's stderr;
- a crash;
- a timeout;
- a missing or non-executable helper;
- invalid JSON.

Repeated identical errors are not re-logged. A missing helper disables
every action and starts no process.

### PipeWire unavailable
- The state shows "PipeWire unavailable", with the helper's message.
- Enable is refused.
- Polling continues, so the GUI recovers by itself when PipeWire returns.

### Preset change
Since M17 this is the Dashboard's Presets card (see
[User presets](#user-presets-milestone-17)). The M14 behaviour below still
applies when the engine has no live control:
- **Routing stopped:** choosing a preset only selects it for the next
  start. The choice is stored in the settings, and the effect pages switch
  to it.
- **Routing running:** a confirmation dialog explains that routing restarts
  for 1–2 s and that bypass is cleared. Then `ciayn-routing restart
  --preset P` runs.
  - The helper refuses this while an installed (persistent) unit is in use.
  - Cancelling changes nothing.

### Global bypass
The GUI's global bypass is the WirePlumber smart-filter bypass
(`filter.smart.disabled`): applications go straight to the output while
CiAYN keeps running.

## Settings (`~/.config/CiAYN/CiAYN Audio.conf`)

| Key | Values |
|---|---|
| `ui/currentPage` | 0–5 |
| `ui/latencyUnit` | `ms` \| `samples` |
| `ui/accent` | `teal` \| `amber` \| `violet` |
| `ui/compact` | bool |
| `routing/preferredPreset` | `neutral` \| `demo` (until M16; M17 migrates it once into the preset store's `startup.json` and removes it) |
| `window/geometry` | QRect |
| `window/maximized` | bool |

- Only GUI preferences are stored, never device or routing state.
- Invalid values are rejected.
- Tests and `--self-test` use a temporary INI file (`--settings FILE`).

**Pitfall, found during M14 testing.** `QML_SINGLETON` uses a type's
*default constructor* in preference to its static `create()`. A
default-constructible `AppSettings` gave QML a second instance on the user
path, and test runs wrote `~/.config/CiAYN`.
- `AppSettings` therefore has no default constructor, and a `static_assert`
  guards this.
- The self-test checks that QML's singletons are the application's own
  instances.

## User interface

- **Theme:** dark, with an accent colour.
- **Sidebar:** Dashboard plus the five effects in chain order. Each entry
  has a status dot (active, off in preset, or bypassed) and its shortcut.
  Below them sit a routing summary and the display preferences.
- **Dashboard:**
  - routing (Enable / Stop / Bypass, processed streams);
  - output: read-only, with CiAYN's actual target and a note that the
    output is chosen in the system's sound settings;
  - audio engine: rate, quantum, latency (reported or expected), graph
    buffering;
  - preset tiles;
  - the clickable effect chain;
  - routing problems with recovery commands;
  - recent activity.
- **Effect pages:**

| Page | Content |
|---|---|
| Equalizer | Real magnitude response and band table (target vs. actual), taps, Kaiser β, group delay. Neutral is shown as "flat (pure delay)", not as a bypass. |
| Clarity | Detector and enhanced bands with real edges, configured and effective maximum boosts, adaptive-control explanation |
| Surround | Mid/Side flow, width and depth meters, all-pass break frequencies (when in use) |
| Reverb | Decay drawn to scale (labelled as the design target), space and mix values |
| Limiter | Static transfer curve, ceiling, lookahead = latency, release. States that live gain-reduction metering is not available yet. |

- **Keyboard:**
  - Ctrl+1…Ctrl+6 switch pages;
  - the platform Refresh key (F5) refreshes the status;
  - Tab moves focus, and Space activates the focused control;
  - focus rings are drawn.

## Build and run

```bash
cmake -S . -B build -G Ninja -DCIAYN_BUILD_PIPEWIRE=ON -DCIAYN_BUILD_GUI=ON
cmake --build build
./build/bin/ciayn-audio-gui
```

**Requirements:** Qt ≥ 6.5 (Core, Gui, Qml, Quick, QuickControls2; Test for
the tests). `CIAYN_BUILD_GUI` defaults to OFF; DSP-only builds never look
for Qt.

**Options:**

| Option | Meaning |
|---|---|
| `--helper PATH` | The `ciayn-routing` to use. Also `$CIAYN_ROUTING_HELPER`. Default: next to the binary, else `tools/` in the source tree. |
| `--binary PATH` | The `ciayn-audio` passed to the helper |
| `--settings FILE` | Use this INI file for GUI preferences |
| `--self-test`, `--screenshots DIR`, `--self-test-routing` | Tests |

## Tests

| Test | What it covers |
|---|---|
| `ciayn_gui_controller_test` (CTest) | Status parsing, argument lists (no shell; metacharacters stay one argument), no overlapping polls, enable / bypass / disable, preset switching with and without confirmation, helper exit errors / crash / timeout / missing helper / invalid JSON, PipeWire unavailable, routing survives controller destruction, settings persistence. Uses a stateful fake helper. |
| `ciayn_gui_qml_startup_test` (CTest) | Loads the real UI offscreen, visits all six pages, checks the QML singletons, fails on any QML warning |
| `ciayn_gui_missing_helper_test` (CTest) | Notice shown, no process started |
| `ciayn_gui_qmllint` (CTest) | qmllint over every QML file; any warning fails |
| `ciayn_preset_info_test` (CTest) | Values and responses of `ciayn-preset-info` |
| `tests/gui/live_gui_routing.py` (manual) | Real routing; since M19 on a private PipeWire + WirePlumber (see below) |

**`tests/gui/live_gui_routing.py`:**
- **Setup:** creates a temporary `ciayn-test-gui` null sink and runs real
  routing restricted to it. **Since M19** it runs on a private PipeWire +
  WirePlumber (`tests/live/measure_rig.py`) whose default output is the
  test sink; the GUI's guard dialog installs the guard there, and
  "transient unit active" became "engine and gate units active, safety
  `processing`".
- **Buttons:** the GUI presses Enable / Bypass / Resume / Stop
  (`--self-test-routing`, which refuses any target that is not a
  `ciayn-test-*` sink). Each state is checked independently against
  `ciayn-routing status` and the PipeWire graph.
- **Window close:** opens the window on the session display while audio
  plays into the test sink, closes it, and checks that routing kept
  running in the same process.
- **Final checks:**
  - the default output is unchanged;
  - nothing is left behind;
  - `~/.config/CiAYN` is untouched.

## Limitations (v1)

- No live parameter control and no live meters (gain reduction, levels).
  Both need a runtime-control API in `ciayn-audio`. **Resolved in M16**
  (below), except level meters.
- Changing the preset while routing runs means a 1–2 s restart. **Since
  M16** only when runtime control is unavailable.
- Only the built-in presets (neutral, demo).
- Linux / PipeWire only. The installed (persistent) unit is managed by the
  CLI (`ciayn-routing install`, then `enable --persistent`), not by the
  GUI.

## GUI v2: live controls (Milestone 16)

### What changed

- Every parameter of the five effects is a control of the **running**
  engine: a slider plus a numeric field, and an **Apply…** step for the
  parameters that need a short reconfiguration.
- The FIR equalizer has a band editor (add, edit, remove, up to the
  engine's `max_bands`).
- Presets are loaded into the running engine (`load_preset`), without a
  restart. The M14 restart path remains the fallback when runtime control
  is unavailable.
- The limiter page shows the engine's live gain reduction, sampled 10×/s.
- The Dashboard shows the connection, the engine state, its live latency,
  the last reconfiguration time and the live preset (with "(modified)").

Nothing about ranges, classes, ramps, defaults or descriptions is
hard-coded in the GUI: all of it comes from `get_parameters`. The GUI only
chooses each control's scale (logarithmic for Hz / ms / s / taps
parameters whose range spans ≥ 20×) and display precision, and the initial
values of a new EQ band (0 dB, 1 octave, at 1 kHz or in the middle of the
widest free gap: no audible change).

### Architecture

```
QML pages ──► EngineControl (QML singleton, C++)                         ciayn-audio
              ├─ parameter store (metadata + engine values + per-parameter UI state)
              ├─ coalescing queue (latest wins; EQ alone; one mutation in flight)
              ├─ ticket tracker (get_ticket polling until terminal)
              ├─ RuntimeClient "control"  ── QLocalSocket ──► set_parameters / load_preset
              └─ RuntimeClient "monitor"  ── QLocalSocket ──► hello, get_status, get_parameters, get_ticket
CiaynController (routing via ciayn-routing; socket path from `status.control_socket`)
```

| File | Role |
|---|---|
| `src/line_framer.{h,cpp}` | Newline-delimited JSON framing (≤ 1 MiB per line) |
| `src/runtime_client.{h,cpp}` | One connection: QLocalSocket (AF_UNIX stream, absolute path), request ids checked in FIFO order, 3 s timeout per request, `hello` handshake (protocol 1 only), reconnection with backoff 0.25 / 0.5 / 1 / 2 / 5 s |
| `src/param_validation.{h,cpp}` | Local validation from machine-readable metadata only |
| `src/engine_control.{h,cpp}` | `EngineControl`: values, sending, tickets, engine identity |
| `qml/components/NumberControl.qml` | Slider + numeric field; emits user edits only |
| `qml/components/ParamControl.qml` | One parameter: label, class badge, control, Apply… / Discard, state marker |
| `qml/components/EqBandEditor.qml` | `equalizer.bands` editor |
| `qml/components/ParamStateMarker.qml`, `ConnectionPill.qml`, `ControlNote.qml` | State texts |

- **Two connections.** The engine holds a mutation's response for up to
  250 ms (until its ticket is terminal) and answers each connection in
  order. Status, metering and ticket polls therefore use a second
  connection and never wait behind a slider drag. This uses 2 of the 8
  client slots.
- **Everything is asynchronous on the GUI thread** (`readyRead`, timers).
  No threads, nothing blocks.
- **Qt stays out of the engine.** The GUI does not link the engine
  libraries; it speaks JSON with `QJsonDocument`. `Qt6::Network` (for
  `QLocalSocket`) is part of qtbase.
- **Socket path:** `status.control_socket` from `ciayn-routing status`, or
  `--control-socket PATH` / `$CIAYN_CONTROL_SOCKET`. A new path (for
  example after a restart) reconnects and re-reads everything.
- The engine drops clients idle for 60 s; the control connection sends a
  `get_status` every 30 s while idle so the next edit does not wait for a
  reconnect.

### Showing values

A control shows the **engine's** configured value (from `get_parameters`),
except while the user's own change of that parameter is being edited,
queued, sent or pending: then it shows the requested value with its state.
Nothing is shown as applied before the engine says so.

| State | Shown | When |
|---|---|---|
| queued / sending | "Sending…" | waiting for the response |
| waiting | "Waiting for the engine…" | `busy` / `reconfigure_in_progress`; retried after 200 ms |
| pending | "Pending" ("… nothing is playing; applies when audio resumes" while suspended) | ticket `pending` |
| applied | "Applied" (with the latency change, if any) | ticket `applied`; the control shows the engine value |
| superseded by our own later ticket | nothing (normal progress) | the newer ticket owns the parameter |
| superseded by another client | "Changed by another client" | the value is re-read |
| rejected | the engine's message + "rolled back" | `reconfigure_failed` / `design_failed`; the engine restored the value |
| cancelled | "Cancelled: reason" (+ whether the value remains configured) | ticket `cancelled` |
| invalid | "Not sent: …" | refused locally (metadata); nothing sent |
| unknown | "Unknown — connection lost" | connection lost while a known ticket was pending |
| uncertain | "Outcome unknown — reconnecting…", then "… engine state refreshed" | connection lost before the response arrived |
| restarted | "Unknown — the engine restarted" | reconnected to a different engine process |
| staged | "Not applied — Apply… reconfigures the engine" | a reconfiguration-class value awaiting confirmation |

Markers persist until the next edit of that parameter. Values are re-read
(`get_parameters`) after every terminal ticket of ours, after a preset
load, after a reconnect, and when `get_status.tickets.issued` grows more
than our own requests explain (another client, such as `ciayn-ctl`,
changed something). There is no periodic parameter polling.

### Sending

- **Live scalars:** latest value wins per parameter; all queued live
  changes go into one `set_parameters`; **at most one mutation is in
  flight**, and the next is sent ≥ 30 ms after the previous response.
  A slider drag therefore produces about 10–30 requests per second
  (measured: 200 updates of 3 parameters in 2 s → 45–48 requests).
- **Equalizer** (`equalizer.bands`, `equalizer.kaiser_beta`): always sent
  alone (the API's rule), at most every 120 ms while dragging; the final
  value is sent when the drag ends. Every band edit sends the whole list.
- **Reconfiguration-class parameters** (`equalizer.tap_count`,
  `reverb.room_size`, `reverb.pre_delay_ms`, `limiter.lookahead_ms`, and
  the EQ group if the engine reports `eq_live: false`) are never sent while
  editing: the value is staged, **Apply…** opens a confirmation dialog,
  and only **Apply** sends it, alone, with `allow_reconfigure: true`.
  Cancel sends nothing. Afterwards the GUI reports "Reconfigured in X ms;
  latency A → B samples (C ms)" from the ticket and `status.reconfigure`.
- **Presets:** `load_preset` without `allow_reconfigure`; if the engine
  answers `requires_reconfigure`, the same dialog lists the parameters
  concerned and **Apply** resends with `allow_reconfigure: true`. A
  successful live load also becomes the preferred preset for the next
  start.

### Local validation

Before sending, values are checked against the **machine-readable**
metadata of `get_parameters` only: `type` (finite numbers; integers),
`min` / `max`, `step` (on the grid from `min`), `parity`
(`equalizer.tap_count` is odd), `max_exclusive_rate_fraction`
(`reverb.damping_frequency_hz` < 0.45 × the engine's rate), and for bands
`max_bands` plus each field's `min` / `max` / `min_exclusive` /
`max_exclusive` (`"nyquist"` resolved from the engine's rate). Description
texts are never parsed. Metadata the GUI does not understand disables the
local check for that parameter: the engine decides. The engine stays
authoritative: the GUI never clamps, and an engine error is shown as the
engine words it, also for values the local check accepted (for example the
combined EQ gain limit, `max_combined_gain_db`, or the reverb memory
limit, which depend on several parameters).

### Engine identity, lost connections and uncertain outcomes

- `hello` carries the engine process's `instance_id`. Every ticket the GUI
  tracks is keyed by `(instance_id, ticket id)`.
- **Same process after a reconnect:** open tickets are recovered with
  `get_ticket` and resolved normally.
- **Different process** (a restart; ticket ids start at 1 again): every
  old association is discarded and never queried, nothing queued is
  replayed, the affected parameters show "Unknown — the engine
  restarted", and all values are re-read. An engine without `instance_id`
  is always treated as a different process.
- The two connections handshake separately; if they report different
  instances (a restart between the two connects), the older one
  reconnects and no ticket is tracked until they agree.
- **Uncertain outcome:** if the connection is lost after a
  `set_parameters` / `load_preset` was written but before its response
  arrived, the engine may have rejected, accepted or applied it. The GUI
  never resends it, never invents a ticket, never claims it applied or
  failed; the parameters show "Outcome unknown", and after reconnecting
  the controls show the engine's actual values. Changes queued but not
  yet sent at that moment are dropped too, not replayed onto a state the
  user has not seen.
- While disconnected every control is disabled and marked stale, and a
  banner says so; values return automatically after reconnecting.

### Derived figures

The pages' derived figures (the EQ magnitude response from the real FIR
coefficients, clarity band edges and threshold, surround break
frequencies, reverb pre-delay samples and memory, the limiter's linear
ceiling, latencies) come from `ciayn-preset-info`. Since M16 it accepts
`--values JSON` (`ciayn-routing preset-info --values`): the engine's
values in effect, applied on top of the preset with the runtime-control
registry's own validation. The GUI requests it when the engine's values
have settled (no change queued, in flight or pending), so the figures
describe the actual configuration ("computed from the values in effect");
while a change is in progress the EQ plot is dimmed and marked
"Updating…". The GUI never designs filters itself.

### Tests

| Test | What it covers |
|---|---|
| `ciayn_gui_runtime_client_test` | Framing; validation from metadata; QLocalSocket against the real simulator's socket path; responses split byte by byte and 5 in one chunk; oversize line, invalid JSON, id mismatch → reconnect; 3 s timeout; server close with outstanding requests; protocol 2 → "unsupported", no retry; idle drop |
| `ciayn_gui_engine_control_test` | Against `ciayn-control-sim`: discovery (21 parameters verbatim), live set (never "applied" before the response), coalescing (≤ 70 requests, 1 in flight, measured by a relay), EQ request shape, own / foreign supersession, rejection and rollback, pending while suspended (1 Hz ticket polls), reconfiguration confirmation (cancel sends nothing), live presets without a helper restart, disconnect / restart, stale tickets across an engine restart (10a), uncertain outcomes through a dropping relay (10b: response lost, dropped before forwarding, engine restarted meanwhile, preset), local validation and verbatim engine errors (11), 184 generated probes where the metadata verdict equals the engine's (11a), unknown metadata left to the engine, polling budget (≤ 12 `get_status` per idle 10 s, 0 `get_parameters`; 10 Hz with the limiter page shown) |
| `ciayn_gui_qml_controls_test` | `ciayn-audio-gui --self-test-controls` with `tests/gui/fake-ciayn-routing-running` and the simulator: every one of the 20 scalar controls set through keyboard input on the real UI, each waiting for "Applied" and verified with `ciayn-ctl`; a slider moved with the arrow keys; an EQ band added, edited and removed; the reconfiguration dialog cancelled, then accepted; the demo preset loaded live; the disconnect banner when the engine stops; no routing command run by the helper; no QML warning |
| `ciayn_gui_controller_test`, startup, missing helper, qmllint | as in v1 |
| `tests/gui/live_gui_controls.py` (manual, PipeWire) | Through the GUI on a temporary `ciayn-test-gui-ctl` sink: ceiling −10 dB → output peak −10.00 dBFS; EQ +6 dB at 1 kHz measured +5.96 dB; width 0 → L/R correlation 1.0; reverb tail with wet 0.3, silent gaps with wet 0; lookahead 5 → 2 ms and the demo preset change the output delay by exactly the reported −144 / +144 samples; no dropouts outside the reconfigurations; 0 xruns; same engine process and instance throughout; routing and its socket survive the GUI; default output unchanged |

### Limitations (v2)

- Live values are not saved: a routing restart, logout or crash returns
  to the startup preset (the pages say so). Saving custom settings needs
  engine support.
- Intermediate slider values are skipped by design (latest wins); the
  engine's ramps keep the audio smooth.
- The gain-reduction meter is a 10 Hz sample of the engine's instantaneous
  meter, not a peak hold. No level meters.
- The derived figures lag the audio slightly (one `ciayn-preset-info` run
  after the values settle, about 10–50 ms plus FIR design time).
- Stage bypass and global DSP bypass are not part of the runtime API v1;
  the routing bypass (WirePlumber) stays on the Dashboard.
- Only the built-in presets.

## User presets (Milestone 17)

The Dashboard's **Presets** card lists the factory presets (read-only) and
the user's saved presets, and replaces the two preset tiles. File format,
storage, engine commands and deletion rules are in
[presets.md](presets.md).

### Source files
- `src/preset_manager.{h,cpp}`: `PresetManager`, a QML singleton over the
  Qt-free `ciayn_presets` library. It provides the rows, the startup
  selection and the operations (create, update, rename, duplicate, delete,
  set startup), each returning `{ok, code, message, …}` with the store's
  message shown verbatim. A `QFileSystemWatcher` (100 ms debounce) follows
  changes made by other programs.
- `qml/components/PresetList.qml`: the card and its dialogs (Save as /
  Rename / Duplicate name dialog with live name validation; Delete with the
  three cases and the startup-replacement selector; Update confirmation;
  "Discard unsaved changes?").
- `EngineControl`: `loadCustom` (a `load_config` mutation with the same
  queue, ticket, uncertain-outcome and confirmation handling as M16
  presets), `saveAs`, `updateActive`, `renamePreset`, `deletePreset`, and
  the engine's identity (`presetSource`, `presetId`, `presetRevision`,
  `detachedFrom`, `startupReport`, `presetsSupported`).

### Behaviour
- **Active** and **modified** come from the engine (`get_status`), never
  from the GUI's selection. **Startup** comes from `startup.json`.
- **Save as…** needs a settled engine (nothing queued or pending). It
  snapshots the engine's values, creates the file, then sends
  `adopt_preset` with those values. If the engine changed meanwhile, the
  preset is kept and the engine shows "modified".
- **Update “X”** (active user preset, modified) writes with the revision
  last read. If another program changed the file, it is refused ("was
  changed elsewhere") and nothing is written.
- **Rename** of the active preset also renames it in the engine
  (`adopt_preset` without values).
- **Delete** follows the three cases of presets.md. When the deleted preset
  is active, `detach_preset` is sent: the engine keeps the sound as
  "Unsaved (was “X”)". A delete made while the GUI was away is detected on
  reconnect, and `detach_preset` is sent then.
- **Loading** a user preset goes live, with the reconfiguration dialog when
  needed. Over unsaved changes, it first asks "Discard unsaved changes?".
- **Routing off:** Load is disabled ("Start routing to load a preset") and
  **Set as startup** is the action. Enable passes no preset (the helper
  uses `startup`), and the effect pages show the startup preset's values
  (`ciayn-preset-info --values` for a user preset).
- **Directory:** `--preset-dir DIR`, else `$CIAYN_PRESET_DIR`, else
  `$XDG_CONFIG_HOME/CiAYN/presets`. Every self-test mode uses a temporary
  directory unless one is given; tests never touch `~/.config/CiAYN`.
- **Factory titles.** Factory presets keep their M16 engine text
  (`neutral`, `demo (modified)`) in the header and notices. The card and
  the "Signal chain" heading use the titles Neutral and Demo.

### Tests
- `ciayn_gui_preset_manager_test`: the manager (listing with invalid and
  incompatible rows, name rules, replacements, migration, the watcher) and
  a deletion while disconnected, then `detach_preset` on reconnect.
- `ciayn_gui_engine_control_test`, `uncertainOutcome` row "e": a lost
  `load_config` response is never resent.
- `ciayn_gui_qml_presets_test` (`--self-test-presets`): the whole workflow
  through the real UI against the simulator, verified with `ciayn-ctl` and
  the files; no routing command is ever run.
- The M16 self-tests use `presetLoad_demo` (the card's Load button) instead
  of the old tile, and accept the discard prompt.

## Preset import, export, backup and restore (Milestone 18)

Formats, conflict rules and the restore transaction are in
[presets.md](presets.md#import-export-backup-and-restore-m18).

### Source files
- `src/preset_jobs.{h,cpp}`: `PresetJobs`, a `QObject` on its own
  `QThread`. It runs one job at a time; each job opens its own
  `PresetStore` and calls the Qt-free library. Progress (*reading*,
  *hashing*, *verifying*, *snapshot*, *staging*, *applying*, *cleanup*)
  is throttled to 20 updates a second and delivered queued; the result map
  arrives once, queued. Cancel is an atomic flag the library polls.
- `src/preset_manager.{h,cpp}`: `exportPreset`, `previewImport`,
  `importPreset`, `createBackup`, `previewRestore`, `restoreBackup`,
  `recover`, `cancelJob`; properties `busy`, `jobKind`, `progress`,
  `progressText`, `canCancel`, `lastResult`; signal `jobFinished(kind,
  result)`. After a job the worker also lists the library, so the GUI
  thread never lists a large library itself. A chosen file must be an
  absolute path.
- `qml/components/PresetTransferDialogs.qml`: the file dialogs
  (`QtQuick.Dialogs`), the import preview and the restore preview.

### Behaviour
- **Export…** on every row (custom and factory). **Import…**, **Back
  up…** and **Restore…** in the card's footer.
- **Import preview:** a status pill (Ready, Needs migration, Already
  present, Name conflict, Incompatible, Corrupted), origin, exporting
  version, warnings, the parameters that differ from Neutral; on a name
  conflict an editable name or "Skip". Import is enabled only when the
  file is importable; Cancel writes nothing.
- **Restore preview:** integrity ("Backup verified: all N checksums
  match", or the exact failure with Restore disabled), Merge / Replace,
  the conflict and startup policies, a per-entry list (added, already
  present, overwritten, added as a copy, restored read-only, omitted,
  removed), an "Omissions — this restore will not be exact" section, and
  the startup change. Replace and overwriting need the confirmation
  checkbox, which says a safety copy is saved first; Cancel is the default.
- **While a job runs:** a strip shows the stage, a progress bar and Cancel
  ("Finishing…" once a restore can no longer be cancelled). Every preset
  change is disabled; Load and the live controls stay available. Reloads
  triggered by the file watcher wait until the job ends.
- **Results** stay in the card: "Restored exactly" only when the restore
  was exact, otherwise "Restored with omissions" and every omission, the
  safety-copy path, and errors verbatim (including "busy").
- **Library busy:** if another program holds the library (a restore), the
  list is kept, the message is shown, and the GUI retries after 500 ms. An
  interrupted restore is recovered before the list is read.
- **Replaced elsewhere:** when the engine detaches the active preset
  because its file was replaced, the card shows "Unsaved (was “X”,
  replaced elsewhere)".

### Tests
- `ciayn_gui_preset_manager_test`: a 60 MB library (1000 × 60 KiB) is
  backed up, verified and restored with slowed writes while a GUI-thread
  timer ticks every 10 ms. The largest pause measured was 11–19 ms
  (limit 100 ms). Also checked: ≥ 10 monotonic progress updates per job,
  one completion, `busy`, one job at a time, cancel during staging
  (nothing changed), a corrupted backup, export / import result maps, a
  busy library (list kept, automatic retry), and recovery of an
  interrupted restore on reload.
- `ciayn_gui_qml_presets_test` (`--self-test-presets`, extended): export;
  import cancelled, then confirmed with the same id; already present; a
  name conflict; backup with the progress strip; merge restore; replace
  restore cancelled, then confirmed (exact, safety copy); a corrupted
  backup; a restore with omissions; an active preset replaced outside the
  GUI (the engine's own detection). File choice: the button opens the
  FileDialog; the test closes it and hands the file to the same handler
  its `onAccepted` calls (the offscreen platform dialog cannot be typed
  into).
- `--self-test-live-transfer` with `tests/gui/live_gui_transfer.py`
  (manual): the same workflow on the real engine, measured in the audio
  (see presets.md).

## Fail-closed routing states (Milestone 19)

Routing is fail-closed since M19 (see [system-routing.md](system-routing.md)).
The GUI follows the helper's `safety` field. When `safety` is absent, as
with a pre-M19 helper, it uses the M14 rules.

| `safety` | `RoutingState` | Pill | Buttons |
|---|---|---|---|
| `off` (guard installed) | `RoutingOff` | Off | Enable |
| `off` (guard missing) | `RoutingGuardMissing` | Off (guard not installed) | Enable → guard dialog |
| `arming` | `RoutingSecuring` | Securing… | — (busy) |
| `starting` | `RoutingStarting` | Starting… | Stop |
| `ready-idle` | `RoutingReadyIdle` | Ready (no audio) | Stop, Bypass |
| `processing` | `RoutingActive` | **Processing** | Stop, Bypass |
| `bypassed` | `RoutingBypassed` | Bypassed | Stop, Resume |
| `failed` | `RoutingFailed` | Failed — muted | **Retry**, Stop |
| `guard-lost` | `RoutingGuardLost` | Guard lost — muted | **Retry**, Stop |
| `stopping` | `RoutingStopping` | Stopping… | — |

**Indicators and notices.**
- "Processing" is shown for exactly one state.
- The failed and guard-lost states also show a notice banner with the
  reason (`failure.step: detail`): audio is muted, never played
  unprocessed.
- Held explicit-target streams are listed under the routing card ("N
  stream(s) held silent: they target …"). They never change the state.

**Explicit, never silent.**
- **Guard missing.** Enable opens the *Install the CiAYN gate guard?*
  dialog, which names the two user files it adds. Accepting runs
  `ciayn-routing guard install` and continues the start. Nothing is
  installed without the dialog.
- **First start.** Enable opens *Turn on CiAYN routing?*. The dialog
  explains three things:
  - applications are muted for a moment and the audio session manager
    restarts once (Bluetooth devices may reconnect);
  - applications stay muted if CiAYN is not ready or fails;
  - streams that target another output are held while CiAYN is on.

  The answer is stored as `routing/introAccepted` in the GUI settings and
  is asked only once.
- The preset-restart dialog now says applications are **muted** during
  the restart (M14–M18: "play directly").

**Controller.**
- New properties: `routingEnabled` (Stop applies, also while failed),
  `canStart`, `canRetry`, `muted`, `failureText`, `heldStreams`,
  `guardInstalled`.
- New slots: `confirmStart()`, `installGuard()`, `retry()`.
- New signals: `startConfirmationRequested()`, `guardInstallRequested()`.
- Commands get 90 s (enable restarts WirePlumber and waits up to 30 s for
  the engine).
- `Config::helperTestArgs` replaces the M14 `testTargetSink`; the
  `--target-sink` option no longer exists. It carries test options set by
  `main.cpp` from `CIAYN_GUI_TEST_UNITS=ciayn-test-…`,
  `CIAYN_GUI_TEST_RUNTIME` and `CIAYN_GUI_TEST_ENV`, and puts them before
  every helper command, status included.
- `--self-test-routing` and the other live self-tests refuse to run without
  `CIAYN_GUI_TEST_UNITS`, so they can only drive a private test stack.

### Tests (M19)

| Test | What it checks |
|---|---|
| `ciayn_gui_controller_test` (CTest) | The `safety` parser; every safety value → state, `muted`, `canStart`, `canRetry`, `routingEnabled`, "Processing" only for `processing`; first-start confirmation asked once and nothing started before it; the guard installed only on request, then the confirmation; failed → Retry (`retry` command) → processing; held streams never change the state; test options before every command |
| `ciayn_gui_qml_states_test` (CTest) | `--self-test-states` with `tests/gui/fake-ciayn-routing-m19`, in the real UI: the guard dialog, then the start dialog, Processing, the held-streams notice, Failed with Retry and Stop, guard lost, ready-idle not shown as Processing, Securing, Stop, a second start without the confirmation, no QML warning |
| `tests/gui/live_gui_lifecycle.py` (manual) | The real GUI, real `ciayn-routing` and real engine on a **private** PipeWire + WirePlumber (`ciayn-test-*` units, private HOME/XDG). The script checks: the guard dialog installs into the private configuration; first-start confirmation, Enable, Bypass, Resume and Stop in the real UI; status polled throughout, never `processing` before the latch; from E2 to the Bypass, 0 direct links and only processed audio; after Stop, applications direct and no gate; the real WirePlumber PID and `~/.config/wireplumber` unchanged |

**Ported to the private stack.** `tests/gui/live_gui_{routing,controls,presets,transfer}.py`
drove the M13–M18 routing on the real session, through a transient unit
restricted to a test sink. That path no longer exists, and enabling on the
real session now restarts WirePlumber. Since the M19 follow-up they run on
a private PipeWire + WirePlumber (`tests/live/measure_rig.py`), with every
original audio measurement and threshold. The GUI drives the private stack
through `CIAYN_GUI_TEST_UNITS` / `CIAYN_GUI_TEST_RUNTIME`. Changes:
- an engine crash (presets) or restart (transfer) must leave the player
  muted in the gate: no direct link (with a positive control: links into
  the gate seen) and no unprocessed block, where M13–M18 expected it to
  play directly;
- pw-top's xrun check covers the engine's `ciayn-audio-capture` node too;
- the routing test's windowed phase needs a display and is reported
  NOT RUN without one, never passed;
- every script ends by checking the real session unchanged and no test
  unit left.

## Effect controls (1.1)

No new page, sidebar entry, card or plot. The layout and theme are
unchanged.

| Where | Addition |
|---|---|
| `EffectPageHeader` (all five pages) | A compact switch in the title row, bound to `<effect>.enabled`. It shows the engine's value, or the requested one while a change is in flight, with the usual marker. It is editable only with a live engine; without one it shows the preset's value. "Turning on…" / "Turning off…" come from `get_status.stages`. While the effect is off, the pill reads "Off (switched off)". |
| Master Limiter | The ceiling is relabelled "Threshold limit (ceiling)". New controls: Output gain (before limiting) and Output pan (balance, shown L100 … centre … R100). While the limiter is off: a warning note in the Settings card and a "No peak limiting" pill. The gain and pan controls are marked *inactive* but stay editable, and the transfer plot shows the bypass line. |
| Differential Surround | The "Stereo image" card gets Delay, Reverse (switch), Wet/dry mix (%) and Low-pass cutoff. The cutoff has an inline On switch; the slider is disabled while it is off. The signal-flow boxes list Delay, Low-pass and Mix. |
| Stereo Reverb | Wet and dry are shown as %. Nothing else changes. |
| Dashboard | An effect card shows "switched off", from the live switch or the preset. |

The limiter warning text is exactly: "No peak limiting — output gain and pan
are inactive while this effect is disabled."

**Generic additions to `ParamControl`:**
- boolean parameters render as a switch;
- a parameter with `off_value` gets an inline On switch, and returns to its
  last value, or `onDefault`, when switched on;
- `displayScale` shows the value scaled (e.g. × 100 for %);
- `inactive` dims the control and labels it.

`ControlNote` accepts a specific `message`, and `warning` styling.

**Tests.** `--self-test-controls`
(`ciayn_gui_qml_controls_test`) now also:
- toggles every boolean switch;
- switches the LP cutoff on, then sets it;
- types the % fields;
- for each header switch, turns it off and on, and checks that the engine
  state follows;
- checks the exact limiter warning text and its visibility, and that gain
  and pan are marked inactive.

It covers 26 parameter controls and 5 effect switches. `qmllint` reports
0 warnings.
