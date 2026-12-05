# CiAYN Audio - Desktop GUI v1 (Milestone 14)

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

The effect pages are **read-only**. The running `ciayn-audio` process has
no runtime-control API yet, so the GUI cannot change parameters live. It
shows no fake sliders; every value displayed comes from the real effect
chain.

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
| Running preset | From the process's `--preset` argument. The process is found through the owning PipeWire client (node `client.id` → client `application.process.id`). |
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
| `routing/preferredPreset` | `neutral` \| `demo` |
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
| `tests/gui/live_gui_routing.py` (manual) | Real routing, with a temporary null sink only (see below) |

**`tests/gui/live_gui_routing.py`:**
- **Setup:** creates a temporary `ciayn-test-gui` null sink and runs real
  routing restricted to it.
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
  Both need a runtime-control API in `ciayn-audio`.
- Changing the preset while routing runs means a 1–2 s restart.
- Only the built-in presets (neutral, demo).
- Linux / PipeWire only. The installed (persistent) unit is managed by the
  CLI (`ciayn-routing install`, then `enable --persistent`), not by the
  GUI.
