# CiAYN Audio - System-Wide Audio Routing (v1)

## Purpose

CiAYN can be enabled as an **opt-in, system-wide** enhancement filter.
Ordinary application playback then passes through the five-effect
`EffectChain` automatically, on its way to whichever physical output the
user has selected.

- CiAYN **never becomes the default output device.**
- When it stops, crashes or is disabled, applications return to direct
  routing on their own.

Verified on Fedora 45, PipeWire 1.6.12 and WirePlumber 0.5.19.

## Architecture decision

| Option | Result |
|---|---|
| **A. WirePlumber smart filter, implemented natively in `ciayn-audio --smart`** | **Selected** |
| A′. `module-filter-chain` hosting CiAYN as a LADSPA plugin | Rejected: needs a plugin ABI wrapper, and gives up the M12 bridge (quiescence, counters, rate handling) |
| A″. The M12 `pw_filter` between two loopback modules | Rejected: extra nodes, copies and buffering |
| B. Virtual sink (null sink / loopback) made the default device | Rejected: changes the user's default, and leaves applications routed into a dead or silent sink when CiAYN fails |
| C. CiAYN's own graph-link manager | Rejected: fights WirePlumber's policy and duplicates it |

**Why the smart filter.** WirePlumber 0.5 already provides each property
we need, and we verified each one in its installed scripts
(`/usr/share/wireplumber/scripts/lib/filter-utils.lua`,
`linking/find-filter-target.lua`, `linking/get-filter-from-target.lua`,
`default-nodes/find-best-default-node.lua`):

- **Insertion:** streams without an explicit target are linked into the
  filter.
- **Following the output:** the filter's output follows the default sink
  (`linking.follow-default-target`, on by default).
- **Not the default:** a smart filter is never chosen as the default node.
- **No feedback:** the filter's own stream is excluded from filter
  redirection.
- **Runtime control:** `filter.smart.*` can be overridden at runtime in
  the `filters` metadata.
- **Fail-safe:** when the filter nodes disappear, a rescan links streams
  directly to the sink again.

Smart filters are active by default in 0.5.19. **No WirePlumber or
PipeWire configuration is needed or installed.**

**Why the M12 node could not be reused.** WirePlumber recognises a smart
filter only as a *pair* of nodes sharing `node.link-group`: a main node
with `media.class = Audio/Sink`, and a stream node with
`media.class = Stream/Output/Audio`. The M12 `pw_filter` is a single node,
has no `media.class` and no link group, so it is invisible to this logic.
The M12 mode is kept unchanged for manual routing and diagnostics
(`ciayn-audio` without `--smart`; see
[pipewire-backend.md](pipewire-backend.md)).

## Smart filter topology

```
 application stream ──► ciayn-audio-sink ┄┄ EffectChain ┄┄► ciayn-audio-output ──► default sink
 (no explicit target)   main node                           stream node            (speakers,
                        Audio/Sink                          Stream/Output/Audio     headphones,
                        capture pw_stream                   playback pw_stream      Bluetooth …)
                        └──────────── node.link-group = node.group = ciayn-audio ───────────┘
```

| Property | `ciayn-audio-sink` (main) | `ciayn-audio-output` (stream) |
|---|---|---|
| `media.class` | `Audio/Sink` | `Stream/Output/Audio` |
| `node.description` | `CiAYN Audio Enhancer` | `CiAYN Audio Enhancer Output` |
| `node.link-group`, `node.group` | `ciayn-audio` | `ciayn-audio` |
| `filter.smart`, `filter.smart.name` | `true`, `ciayn-audio` | `true`, `ciayn-audio` |
| `filter.smart.target` | unset: follow the default output (tests: `--smart-target`) | same |
| format | F32 planar, FL/FR, graph rate; `resample.disable = true` | same; channel mixing allowed (no `stream.dont-remix`), see below |
| other | `node.virtual = true`, `state.restore-target = false` | `node.passive = true`, `state.restore-target = false`, `state.restore-props = false` |

- **`node.passive`:** an idle CiAYN output doesn't keep the device awake.
- **`state.restore-*`:** WirePlumber can never pin CiAYN's output to a
  remembered device or volume. It always follows the default output at
  unity gain.

### Processing and scheduling (same scheme as PipeWire's `module-loopback`)

**Connect flags:**
- playback: `AUTOCONNECT | MAP_BUFFERS | RT_PROCESS | TRIGGER`. It is
  connected **first**, so it is active before capture triggers it.
- capture: `AUTOCONNECT | MAP_BUFFERS | RT_PROCESS | ASYNC`.

**Per cycle:**
1. The capture `process()` calls `pw_stream_trigger_process(playback)`.
   If the playback isn't ready, capture buffers are recycled.
2. The playback `process()` dequeues the newest capture buffer (planar
   `datas[0]` = FL, `datas[1]` = FR, valid samples from the chunk) and a
   playback buffer (capacity from `maxsize`).
3. It calls the **unchanged M12 `StereoBridge::process()`**: one copy in
   to out, then the EffectChain in place, plus the missing-buffer,
   capacity, chunking and rate rules.
4. The cycle length and rate come from `SPA_IO_Position`.
5. Both buffers are queued back.

**Connection and teardown.**
- The streams are created on an explicit `pw_core`, not with
  `pw_stream_new_simple`, so a lost **server** can be told apart from
  ordinary stream relinking:
  - A core error `-EPIPE` on `PW_ID_CORE` means the PipeWire server or
    its transport is gone (crash, restart, closed socket). `ciayn-audio`
    then exits with **status 1**, so a supervising systemd unit restarts
    it.
  - Stream states such as `unconnected` or `paused`, which happen while
    WirePlumber relinks during default switches, hotplug or bypass, are
    **not** fatal. CiAYN stays alive with the same nodes, and is linked
    again.
  - Only a stream `error` state (e.g. failed negotiation) also ends the
    process.
- Shutdown deactivates both streams, then destroys **capture before
  playback**, the `module-loopback` order. Capture's real-time callback
  triggers the playback stream, so the playback must outlive it.
- **Single instance.** `ciayn-audio --smart` takes a non-blocking `flock`
  on `$XDG_RUNTIME_DIR/ciayn-audio-smart.lock` before creating any node.
  If another instance holds it, the process exits with **status 3** and
  touches nothing. The kernel releases the lock when the holder exits or
  crashes. The M12 manual mode doesn't take the lock.

The main loop re-prepares on a 50 ms timer and publishes
`SPA_PARAM_ProcessLatency` = 751 samples on the playback stream, as in
M12. There is no allocation, lock or logging in either callback.

**Measured bug and fix.** The first implementation connected capture
without `ASYNC`. Capture then ran only every other graph cycle, so the
output alternated between audio from the wrong cycle and silence.

A ramp test (each sample's value encodes its index) made this visible.
A comparison with `pw-loopback` and PipeWire 1.6.0's `module-loopback.c`
identified the missing flag and connect order. After the fix, the output
is bit-exact.

## Routing behaviour

**Which streams are processed.** Streams with **no explicit target** are
processed: the normal case, where the application plays "to the default
output".

Streams the user has **pinned to a specific device** (e.g. moved in
pavucontrol or GNOME settings to "Speakers") are not redirected through
CiAYN. This is WirePlumber's smart-filter semantics for a targetless
filter, and it lets users exclude an application deliberately.

**Following the selected output.**
- When the default output changes, WirePlumber moves CiAYN's output
  stream to the new device. Applications stay connected to CiAYN.
- The adapter on CiAYN's output converts its FL/FR to the device's
  channel layout with PipeWire's channel mixer. Measured with temporary
  test sinks:
  - **stereo:** identity, bit-exact;
  - **mono:** 0.5·L + 0.5·R;
  - **5.1:** processed L/R unchanged on FL/FR, with FC, LFE, RL and RR
    silent (no upmix with the default PipeWire settings).
- The first version set `stream.dont-remix = true`. A mono device then
  received **only the left channel**, so that property was removed.
- An application playing more than two channels is mixed down to stereo
  at `ciayn-audio-sink`, because CiAYN processes stereo.
- On the built-in card, plugging in headphones is a port switch on the
  same ALSA sink, so routing doesn't change.

**Device disconnection and reconnection.**
- When the selected output disappears, WirePlumber chooses the next-best
  default and CiAYN follows.
- When it returns and is the configured default again, CiAYN follows
  back.

**No doubled playback, no feedback.**
- WirePlumber links each stream to exactly one target: the filter, or the
  device when CiAYN is absent or bypassed.
- The filter's own stream is never redirected into a filter.
- `ciayn-routing status` checks the live graph for duplicate paths,
  feedback links, multiple outputs and CiAYN-as-default. It only detects
  *direct* CiAYN → CiAYN links; longer loops through other tools (e.g. a
  user-made loopback from a monitor) aren't analysed.
- Only one CiAYN instance can run: the lock in `ciayn-audio --smart`,
  plus the refusal in `ciayn-routing enable` described below.

### Warning: "CiAYN Audio Enhancer" selected as the default output

CiAYN's sink is visible in sound settings (GNOME, pavucontrol) like any
output. WirePlumber never *chooses* a smart filter as the default, but it
honours an explicit **user** selection (`default.configured.audio.sink`).
If the user picks "CiAYN Audio Enhancer":
- CiAYN's output follows the default, i.e. itself.
- WirePlumber refuses to link a node into its own link group, so
  **audio is silent while CiAYN runs**.
- WirePlumber persists the choice.

Neither `ciayn-audio` nor `ciayn-routing` ever changes the default, so
they don't "fix" this automatically. Instead:
- `ciayn-routing status` reports it as a problem and prints a **WARNING**
  with recovery commands naming the real outputs;
- `ciayn-routing enable` prints the same warning;
- stopping CiAYN restores sound (WirePlumber falls back to a real
  device).

Recovery:

```sh
wpctl status                                    # find your real output's id
wpctl set-default <id>                          # select it again
# or forget the selection and let WirePlumber choose the best output:
pw-metadata 0 -d default.configured.audio.sink
```

**Channel mapping.** Application FL/FR map to `ciayn-audio-sink`
playback FL/FR, then to EffectChain L/R, then to `ciayn-audio-output`
FL/FR. This was verified bit-exactly per channel (see Validation).

## Fail-safe behaviour

| Event | What happens | Measured |
|---|---|---|
| `ciayn-routing disable` / clean stop (SIGINT, SIGTERM) | Nodes removed; WirePlumber links streams directly to the current output | ~84–92 ms to relink |
| Crash (SIGKILL) | Same: the nodes vanish with the process | ~87–93 ms |
| `bypass on` | CiAYN keeps running, unlinked; streams go directly to the output | ~22–30 ms |
| Restart after stop or crash | Already-playing streams are moved back into CiAYN | ~18–29 ms |
| Service process crashes (transient unit, live-tested) | Direct routing at once; systemd `Restart=on-failure` restarts it after 2 s, and streams go back through CiAYN | direct in ~63–69 ms, through CiAYN again ~2.1–2.2 s after the crash |
| PipeWire server lost (live-tested on a private daemon) | `ciayn-audio` exits with status 1 (not a zombie), so `Restart=on-failure` applies | exit ~1 ms after the server died |
| Selected output removed (targeted test) | Output stream unlinked; same process and nodes stay alive and relink when it returns | relink ~16–19 ms |
| Second instance | Refused: `ciayn-audio --smart` exits 3; `enable` refuses | — |

**Bypass metadata never goes stale.** PipeWire removes `filters`
metadata entries together with their node. This was verified live: a
bypass set before stop or crash is gone afterwards. `ciayn-routing
disable` also clears an entry left for the old node id, *after*
stopping. Clearing it before would briefly re-route applications
through CiAYN.

No silent dead sink is ever left behind. CiAYN's sink exists only while
its process runs, and it is never the default. The physical default is
never changed by CiAYN or by `ciayn-routing`.

## User control: `tools/ciayn-routing`

A stdlib-only Python script.

| Command | Effect |
|---|---|
| `ciayn-routing status [--json]` | Routing on/off/bypassed, service state, default output, which streams go through CiAYN and where its output goes, graph health check (exit 1 on problems) |
| `ciayn-routing enable [--preset P] [--preset-dir DIR]` | Starts routing until disabled or logout. The preset defaults to `startup` (the user's startup preset, M17); the absolute preset directory is always passed to the engine. Uses the installed unit if present, otherwise a **transient** `systemd-run --user` unit `ciayn-audio-routing` (no files). Clears a runtime bypass. **Refuses** if the other unit is running or a CiAYN filter already exists outside systemd; reports "already running" for its own unit. |
| `ciayn-routing enable --persistent` | (after `install`) `systemctl --user enable --now ciayn-audio`: also starts with PipeWire at every login |
| `ciayn-routing disable` | Stops routing, removes autostart; applications go direct |
| `ciayn-routing bypass on\|off` | Runtime bypass through the `filters` metadata (`filter.smart.disabled`); not persistent |
| `ciayn-routing install [--preset P] [--preset-dir DIR]` | Copies the binary and writes the user unit (`ExecStart=… --smart --preset startup --preset-dir DIR` by default). **Starts nothing.** |
| `ciayn-routing restart [--preset P] [--preset-dir DIR]` | Restarts the transient unit (used by the GUI when live control is unavailable) |
| `ciayn-routing uninstall` | Stops and disables, removes exactly the installed files, restores any backup |

`status` also reports `control_socket`: the runtime-control socket (M15) of
the running instance, taken from its `--control-socket` argument or the
default `$XDG_RUNTIME_DIR/ciayn-audio/control.sock`. It is `null` when
control is disabled or the socket is absent. Live parameter changes go
through `tools/ciayn-ctl`. See [runtime-control.md](runtime-control.md).

**Presets (M17).** `P` is `neutral`, `demo`, `startup` or `custom:<id>`;
the default is `startup`. The engine resolves it at each start, before the
first audio cycle, so a crash restart (`Restart=on-failure`, same argv), a
re-enable and a reboot with the installed unit all run the current startup
preset. If it cannot be loaded, the engine runs neutral and reports why in
`get_status.startup`; it does not crash-loop. `status.running_preset`
shows the argv value (`startup`, `custom:<id>`); the engine's real
identity is in `ciayn-ctl status`. The preset directory is resolved by the
tool (`$XDG_CONFIG_HOME/CiAYN/presets`) and passed as an absolute path,
because the systemd user manager may not share the shell's environment.
Values with `%` or `$` are escaped for the unit file. See
[presets.md](presets.md).

`enable --preset demo` selects the preset for a transient run.
`--binary PATH` selects the `ciayn-audio` to use. The default is the
installed copy, else `build/bin/ciayn-audio`.

### Installation (user level, no root)

| File | Purpose |
|---|---|
| `~/.local/lib/ciayn-audio/ciayn-audio` | copy of the binary (so the service doesn't depend on the build tree) |
| `~/.config/systemd/user/ciayn-audio.service` | user unit (`$XDG_CONFIG_HOME` respected) |
| `~/.local/share/ciayn-audio/manifest.json` | what was installed, SHA-256 of each file, backups |

The unit runs `ciayn-audio --smart --preset <preset>`. It has:
- `After=pipewire.service wireplumber.service` and
  `Requires=pipewire.service`;
- `PartOf=pipewire.service`;
- `Restart=on-failure`, `RestartSec=2`;
- `RestartPreventExitStatus=3`, so an instance conflict never loops;
- `StartLimitIntervalSec=60`, `StartLimitBurst=5`;
- `WantedBy=pipewire.service`, which takes effect only after
  `enable --persistent`.

The transient unit gets the same `Restart*` and `StartLimit*`
properties. `systemd-analyze --user verify` accepts the generated unit,
checked on a copy in a temporary fake HOME.

**Service lifecycle.**

| Situation | Expected behaviour | Tested |
|---|---|---|
| CiAYN process crashes | Restarted after 2 s; direct routing meanwhile | **Live**, transient unit (SIGKILL of the main PID: NRestarts 1, new PID, routed again) |
| PipeWire server crashes or is killed | `ciayn-audio` exits 1 at once, then `Restart=on-failure` starts it again; `Requires=` and `After=` order it after PipeWire's own restart | The exit: **live** on a private PipeWire daemon. The systemd restart cycle against the real PipeWire: **not tested** (it would interrupt your audio) |
| `systemctl --user restart pipewire` | `PartOf=` propagates the restart to CiAYN | **Not tested** (systemd semantics) |
| `systemctl --user stop pipewire`, later started again (incl. socket activation) | CiAYN stops with it. With `enable --persistent`, `WantedBy=pipewire.service` starts it again with PipeWire. With plain `enable`, it stays **off** until enabled again: a documented limitation that fails safe (direct routing) | **Not tested** |
| 5 failures within 60 s | Unit stays failed; applications on direct routing; `ciayn-routing enable` (or `systemctl --user reset-failed`) to retry | **Not tested** |
| Another instance holds the lock | Exit 3, no restart | **Live**: direct start gives exit 3; `enable` gives "already running" |
| Login autostart (`enable --persistent`) | Starts with PipeWire at login | **Not tested** (no persistent install on this machine, by instruction) |

**Safety rules:**
- Never root.
- No WirePlumber or PipeWire configuration.
- A foreign file in the way is renamed to `*.ciayn-backup-<timestamp>`,
  and restored on uninstall.
- **Transactional manifest:** the backup is recorded in the manifest
  *before* the foreign file is moved. Every step updates it, and it is
  marked `complete` at the end. An install that fails midway can be fully
  undone by `uninstall`; tested by fault injection.
- **The earliest backup wins:** a re-install never replaces the recorded
  backup of the user's original file.
- Re-install overwrites only files whose hash matches the manifest.
- A file the user edited after installation is kept as
  `*.ciayn-modified` (on re-install and on uninstall) rather than deleted,
  and never becomes the "original".
- **Lost manifest:** a unit file starting with the `# Installed by
  ciayn-routing` header, or a byte-identical binary, is recognised as
  CiAYN's own and is not backed up as if it were foreign.
- `uninstall` also removes a leftover `pipewire.service.wants/` autostart
  link pointing to the CiAYN unit.
- Unrelated files are never touched (tested byte-for-byte).

**Status during development:** nothing was installed on the development
machine. Install and uninstall were tested only in temporary fake HOME
directories (`--home DIR`, which also disables systemctl).

## Manual recovery

If audio ever seems stuck:

```sh
tools/ciayn-routing disable                            # stop routing (transient or installed)
systemctl --user stop ciayn-audio ciayn-audio-routing  # same, directly
pkill -f 'ciayn-audio --smart'                         # last resort: WirePlumber relinks on its own
tools/ciayn-routing bypass off                         # remove a runtime bypass
pw-metadata -n filters <ciayn-audio-sink id> filter.smart.disabled true Spa:String:JSON  # manual bypass
wpctl status                                           # check the default output
wpctl set-default <id>                                 # select your output (only if you changed it)
pw-metadata 0 -d default.configured.audio.sink         # forget a manual default selection (e.g. CiAYN)
tools/ciayn-routing uninstall                          # remove everything installed
systemctl --user restart wireplumber                   # last resort: re-run the routing policy
```

## Validation

**Unit tests (CTest), deterministic:**
- `ciayn_routing_tool_test`, 38 checks:
  - install and uninstall in a fake HOME: manifest, backup and restore,
    unrelated files, idempotence, modified files, missing binary;
  - the earliest backup kept across re-install of an edited file;
  - a failed install undone byte-for-byte;
  - lost manifest;
  - autostart link removal;
  - unit hardening lines;
  - single-instance `enable` logic with mocked systemctl and graph;
  - graph analysis on synthetic pw-dump graphs: healthy, duplicate path,
    feedback, two sinks, non-sink output, CiAYN as effective or
    user-selected default with recovery hints, dangling output, bypass,
    not running, two instances.
- `tests/tools/routing_validation_selftest.py` (not in CTest; it needs
  numpy), 4 checks, using throw-away `sleep` processes:
  - a child dies when the validation script is SIGKILLed;
  - the parent-death race: a child whose parent is already gone when the
    death signal is armed kills itself before exec;
  - the guardian runs its cleanup on a hard kill;
  - a dismissed guardian doesn't.
- The M12 `ciayn_stereo_bridge_test` covers the processing the smart mode
  reuses.

**Live: `tools/routing_validation.py <ciayn-audio> <work dir>`.** Only
temporary objects are used:
- null test sinks owned by a `pw-cli` child;
- test clients with `state.restore-* = false`;
- child processes or a transient unit.

Players target only test sinks, so nothing reaches the speakers.

**Hard-kill safety:**
- SIGTERM and SIGHUP run every `finally`: default restore, sinks,
  children, `disable`.
- Every child (`pw-cli` test sinks, `pw-play`, `pw-record`,
  `ciayn-audio`, the private daemon) gets `PR_SET_PDEATHSIG(SIGKILL)`,
  and checks its parent PID right after arming it, to close the race
  with a parent that died first.
- A guardian child (PDEATHSIG SIGTERM, which stays blocked until its
  handler is installed) restores the default selection and the
  WirePlumber state file (Phase B), or stops the transient unit
  (Phase C), if the script is SIGKILLed.
- A start-up guard refuses to run on leftovers of an earlier run, and
  prints the recovery commands.
- **Verified live:** SIGTERM and SIGKILL in the middle of Phase A (exit
  143 / 137) left no node and no test process; the default was
  unchanged.

- **Phase A**, targeted filter; the default is untouched:
  - automatic insertion, with no direct link and a healthy graph;
  - neutral: **bit-exact** per channel, delayed by 751 DSP + 2048
    (one graph cycle, as with `pw-loopback`);
  - ProcessLatency 751;
  - peak = ceiling with 0 dBFS input;
  - demo processed;
  - bypass on/off, exact processed → direct → processed;
  - clean shutdown;
  - 0 xruns.
- **Phase B**, targetless, following the default output (temporary
  default switch, approved by the user and restored in `finally`):
  - The test sink A outranks the built-in output, so every fallback lands
    on a test sink.
  - Sequence: follow default A → B; B disconnected (to A); B reconnected
    (back to B); SIGINT; restart; SIGKILL; restart; bypass on/off — all
    while one untargeted player keeps playing.
  - A single 4-channel recorder captures both test sinks on one timeline.
  - The same CiAYN process and nodes survive the default switch, removal
    and reconnection.
- **Phase A** also covers:
  - a second instance is refused (exit 3);
  - a removed and returning target sink: CiAYN stays alive and relinks;
  - bypass metadata is gone after shutdown.
- **Phase M:** mono and 5.1 test sinks; the per-channel least-squares fit
  of output against the dry L/R is shown above.
- **Phase C:** the real `ciayn-routing` CLI (`enable` as a transient
  systemd unit restricted with `--target-sink`, `status --json`). It
  also checks:
  - "already running" and exit 3 for a second instance;
  - SIGKILL of the unit's main PID, then automatic restart;
  - `bypass on/off`;
  - `disable` while bypassed leaves no metadata.
- **Phase D:** a private, throw-away PipeWire daemon (minimal config, own
  socket, no devices). `ciayn-audio --smart` connects to it; killing the
  daemon must make CiAYN exit with status 1. The real PipeWire is never
  touched.

**Results** (hardening run, Release build, i5-13450HX, 48 kHz, quantum
2048): **62/62** checks passed over phases A, M, B, C and D.

The Debug build passed A, M, C and D before the mono fix, except two
checks:
- mono failed while `dont-remix` was still set;
- Phase D failed until its private config got `core.daemon = true`.

Both then passed.

| Measurement | Result |
|---|---|
| End-to-end, neutral | exact input delayed by 2799 = 751 DSP + 2048 graph, both channels, error 0 |
| Peak with 0 dBFS input | 0.891251 = −1 dBFS ceiling |
| Follow default / device removed / returned | ~21 / ~20 / ~21 ms to relink (earlier runs: up to 98 ms) |
| Clean stop / crash → direct routing | ~70 / ~70 ms (earlier runs: up to 93 ms) |
| Longest silence over 16 s with 9 routing events | 85 ms (earlier runs: 101 ms) |
| Service crash → restarted and routed again | ~2.1 s (`RestartSec=2`) |
| PipeWire server lost → `ciayn-audio` exit | ~1 ms, status 1 |
| Mono / 5.1 outputs | 0.5·L + 0.5·R / FL = L, FR = R exactly, rest silent |
| Audio on two outputs at once | 0 ms (no doubled playback) |
| Bypass switch gaps | ≤ 42.7 ms (one cycle) |
| xruns (`pw-top` ERR) on CiAYN and test sinks | 0 |
| `pw-top` BUSY, ciayn-audio-output (Release) | ~0.7–0.9 ms per 2048-frame cycle (B/Q 0.02); earlier runs 0.9–2.5 ms |
| Default output after the tests | Built-in Audio Analog Stereo; configured default unset, as before |

**State after testing:**
- WirePlumber persisted the temporary configured default in
  `~/.local/state/wireplumber/default-nodes`, a file that didn't exist
  before.
- The validation removes such a test-only file. WirePlumber can rewrite
  it (empty) a moment after the restore, so the check settles twice, 2 s
  apart. In the final Phase B run the file stayed absent; an earlier run
  left an empty copy, which was removed.
- `stream-properties` and `default-routes` are byte-identical to before.
- Earlier M12/M13 exploratory runs, made before test clients set
  `state.restore-props=false`, left WirePlumber volume entries (all
  volume 1.0) for `pw-play`, `pw-record` and `ciayn-test-A` in
  `stream-properties`. They are harmless and were left in place rather
  than editing WirePlumber's live state.

## Known limitations (v1)

- **Pinned streams bypass CiAYN.** Streams with an explicit target device
  aren't processed: a property of WirePlumber's targetless smart filters.
- **Not tested with real devices:**
  - No Bluetooth device was available, so Bluetooth was not tested;
    device switching and hot-plug were tested with temporary test sinks.
  - The AirPlay (RAOP) sink on this machine was excluded from all tests.
  - Headphone jack switching was not exercised.
- **No real speakers in the tests:** playback through the real speakers
  with CiAYN inserted was not done. The live tests used test sinks only,
  so hardware latency and device xruns with CiAYN aren't measured.
- **Graph latency:** in addition to the 751-sample DSP latency, the
  smart-filter path adds one graph cycle, as `pw-loopback` does: 2048
  samples at this machine's quantum.
- **Brief silence on events:** up to about 100 ms on stop, crash or
  device changes; about 50 ms when CiAYN first starts processing (chain
  preparation); fresh DSP state after a sample-rate change (M12
  behaviour).
- **Settings:** the preset given to `enable` is the startup preset. Since
  M15, parameters and presets can be changed live through the control
  socket (`tools/ciayn-ctl`); these changes are not persisted across
  restarts. The GUI does not use them yet (M16).
- **Bypass doesn't persist:** it lives in WirePlumber's runtime `filters`
  metadata, keyed by node id, so it is lost on restart. PipeWire drops it
  with the node, so it never goes stale.
- **Selecting CiAYN as the default output silences audio** while it
  runs. It can't be prevented without changing the user's default; it is
  warned about and recoverable (see above).
- **Multichannel applications** are mixed down to stereo at CiAYN's
  input. Mono and 5.1 *outputs* were tested only with null sinks.
- **Rate changes:** the adapters don't resample (`resample.disable`).
  On a graph-rate change the chain re-prepares (M12 behaviour); this is
  unit-tested only.
- **Installed service not live-tested:** `install`, `enable --persistent`,
  login autostart, PipeWire restart/stop propagation, start-limit
  behaviour and `uninstall` were not exercised against the real systemd
  user manager, by instruction. The persistent installation is therefore
  **untested**. What was tested:
  - file handling, in fake-HOME tests;
  - the generated unit, with `systemd-analyze verify`;
  - the crash restart, single instance and server-loss exit, through the
    transient unit and a private daemon.
- **Plain `enable` + PipeWire stop:** after an explicit PipeWire stop and
  a later start, a non-persistent installed unit stays off; it fails
  safe. Use `enable --persistent`, or re-run `enable`.
