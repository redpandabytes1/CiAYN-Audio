# CiAYN Audio - System-Wide Audio Routing (v2, fail-closed, M19)

## Purpose

CiAYN Audio processes every application that plays without a fixed output
device, system-wide, through the WirePlumber smart-filter mechanism. The
default output device stays your choice: CiAYN follows it and never changes
it.

Milestone 19 makes routing **fail-closed**. While routing is turned on, an
application is either processed by CiAYN or silent. It is never played around
CiAYN unprocessed, unless you choose that explicitly ("Bypass" or "Stop
routing").

Milestones 13–18 were fail-open. When CiAYN's nodes were absent (not started
yet, crashed, restarting) WirePlumber linked applications straight to the
output. M19 also found a WirePlumber startup race that defeats a gate by
itself; see *Gate guard* below.

## Known limitations (read first)

- **Links made by hand bypass CiAYN.** `pw-link`, qpwgraph, Helvum, or any
  tool that creates PipeWire links directly can connect an application to an
  output around CiAYN. Such links do not go through WirePlumber's
  `select-target` policy, so the gate guard never sees them. CiAYN neither
  removes nor reports them. Moving a stream with `pactl move-sink-input` or a
  sound-settings panel goes through WirePlumber and *is* covered.
- **Removing CiAYN's WirePlumber drop-in behind its back.** If you delete
  `wireplumber.service.d/50-ciayn-gate-guard.conf` by hand while routing is
  on and then restart WirePlumber, WirePlumber runs without the guard. Status
  reports `guard-lost` (detected within one poll, about 20 ms in the tests)
  and the engine is not reported as processing, but links made by that
  unguarded WirePlumber are not prevented.
- **WirePlumber version.** The guard depends on WirePlumber internals and is
  tested with **0.5.19** only. With any other version `enable` refuses to
  turn routing on. If WirePlumber is upgraded while routing is on, the
  guard's self-check fails and audio stays muted (fail-closed) until you run
  `ciayn-routing disable` or install a CiAYN release tested with the new
  version. `ciayn-doctor` reports the version.
- **Explicit-target streams are held while CiAYN is on.** An application set
  to play to one specific other output is held silent and listed, see
  *Explicit targets*.
- **Every enable restarts WirePlumber once.** Applications are muted for a
  moment; WirePlumber-owned devices are recreated, so Bluetooth audio devices
  may reconnect. WirePlumber 0.5.19 cannot load the guard at runtime.
- **A broken guard or gate silences all audio** while routing is on,
  including streams that would not pass through CiAYN. This is fail-closed
  by design; `ciayn-routing disable` (or "Stop routing") recovers.
- **Only the user-level session is covered.** Nothing is installed
  system-wide, and only the user's own WirePlumber is guarded.

## Topology

```
 applications (no fixed output)
        │  linked only into the gate while routing is on
        ▼
 ┌────────────────────────────┐      lingering null sink, owned by PipeWire:
 │ ciayn-audio-sink  (gate)   │      outlives the engine; filter.smart,
 │ Audio/Sink, ciayn.gate=1   │      node.link-group = ciayn-audio,
 └─────────────┬──────────────┘      ciayn.gate.instance = <32 hex>
               │ monitor ports
               ▼
 ┌────────────────────────────┐
 │ ciayn-audio-capture        │  Stream/Input/Audio, target = the gate,
 │   ciayn-audio --smart      │  stream.capture.sink, node.dont-fallback,
 │   EffectChain + latch      │  node.passive, no link group
 │ ciayn-audio-output         │  Stream/Output/Audio, link group ciayn-audio
 └─────────────┬──────────────┘
               ▼
        the default output (your choice; CiAYN never changes it)
```

- **The gate** is created by `ciayn-audio --gate ensure` with
  `object.linger=true`, so PipeWire, not CiAYN, owns it. If the engine
  stops, crashes or restarts, the gate stays, so applications stay linked to
  a sink nobody reads and are **silent**. `--gate ensure` runs under a lock
  (`$XDG_RUNTIME_DIR/ciayn-audio-gate.lock`). It keeps exactly one valid
  gate (the oldest one with the requested target) and removes the others.
  `--gate remove` and `--gate status` (JSON) complete it. The engine also
  runs `ensure` at start, so it is idempotent with or without units.
- **Gate start after a PipeWire (re)start.** systemd starts the gate unit as
  soon as PipeWire's process has started, which can be before its socket
  accepts connections (a restart without socket activation). `ensure`
  therefore retries the *connection* with a bounded backoff (50 ms doubling
  to 1 s, at most ~10 s, about 14 attempts), logging each retry, and holds
  no lock and changes nothing meanwhile. Only "PipeWire not reachable" is
  retried; libpipewire reports every socket-level failure as `EHOSTDOWN`,
  plus a disconnect before any change. Everything else fails at once and is
  never hidden: a server that accepts but does not answer within 5 s, any
  error after a create or remove was sent, the lock, and the final
  verification. When the budget is spent, the unit fails with
  `PipeWire not available after N attempts in X s`. Fail-closed is
  unchanged: the unit succeeds only after the gate is verified, and the
  WirePlumber drop-in and the engine have `Requires=`/`After=` on it, so
  nothing is routed before that. `TimeoutStartSec=40` covers the budget,
  the lock and the answers.
- **The engine** (`ciayn-audio --smart`) captures the gate's monitor and
  plays to the default output. Its output stream is in the gate's link
  group, so WirePlumber treats gate and engine as one smart filter.

Because the engine creates the gate, starting `ciayn-audio --smart` by hand
on a session leaves a gate behind after it exits. Applications are then
silent although routing is "off". `ciayn-routing status` reports this as
`failed` (step `gate`), and `ciayn-routing disable` (or "Stop routing")
removes it.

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
3. It calls the M12 `StereoBridge::process()`: one copy in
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


M19 adds the **output latch** behind `process_frames` (see *Readiness*).
Nothing else in the real-time path changed.

## Gate guard (WirePlumber hook)

**Why it is needed.** WirePlumber 0.5.19 handles every stream that exists
when it starts *immediately* (`linking/linkable-added-immediate`), before
its filter list has been filled. Measured in step 0 of M19: in 25 of 25
WirePlumber restarts, pre-existing streams were linked **directly to the
device** for a few milliseconds before being moved into the gate, with raw
audio in 9 of 25, *although the gate already existed*. Ordering systemd
units cannot close that window; a hook in WirePlumber's own policy can.

**What it is.** It consists of two user-level files, installed only on
request (`ciayn-routing guard install`, or the GUI's prompt). Nothing under
`/usr/share` is touched, and the stock `main` profile is not changed.
- `~/.local/share/wireplumber/scripts/ciayn/gate-guard.lua`
- `~/.config/wireplumber/wireplumber.conf.d/90-ciayn-gate-guard.conf`,
  which defines the component and a profile
  `ciayn-guarded = { inherits = [ main ], hooks.ciayn.gate-guard = required }`.

While routing is off, WirePlumber runs the stock profile and the guard is
not loaded. Even if it were loaded, it would be inert without its start
token.

**Arming.** While routing is on, CiAYN's drop-in
`wireplumber.service.d/50-ciayn-gate-guard.conf` does three things:
- starts WirePlumber with `-p ciayn-guarded`;
- passes `CIAYN_GATE_GUARD=1` and a fresh `CIAYN_GATE_GUARD_NONCE`;
- adds `Requires=`/`After=` on the gate unit.

The hook is armed from the moment it loads. It creates its own `ciayn-guard`
metadata, owned by WirePlumber, and publishes three keys:
- `state = armed`;
- `active = "<nonce> <version>"`, the activation echo;
- `held`, the streams it currently holds.

`ciayn-routing` considers the guard **effective** only if all of these hold:
- `state` is `armed`;
- the nonce matches the drop-in;
- the metadata's owner process is the current `wireplumber.service` MainPID.

**Three `select-target` hooks.** Each acts on playback streams outside the
`ciayn-audio` link group; capture streams and the engine are exempt.

| Hook | Position | While armed |
|---|---|---|
| `hold` | before `find-defined-target` | gate not registered as a smart filter yet: stop the event (the stream stays unlinked) |
| `confine` | after `get-filter-from-target`, before `prepare-link` | the resolved target is not the gate: remove any existing direct link and hold the stream (see *Explicit targets*) |
| `veto` | after `prepare-link`, before `link-target` | second layer: clear any target that is not the gate |

The hooks only ever block or unlink; they never re-route. On load, the
script checks that the `filter-utils` functions it relies on exist. It is
`required` in the profile, so a failed load stops the guarded WirePlumber:
nothing links, which is fail-closed.

**Disarm.** On an explicit disable, CiAYN writes `disarm=1` to `ciayn-guard`.
The hook then passes everything through at once, so a running guarded
WirePlumber does not need a restart. It returns to the stock profile at its
next start, because the drop-in is gone.

**Compatibility check** (`ciayn-routing guard check`, step E0 of enable). It
refuses when any of these holds:
- WirePlumber is not 0.5.19;
- the guard files are missing or modified;
- another user drop-in overrides WirePlumber's `ExecStart`;
- a user fragment defines its own `ciayn-guarded` profile.

The check only reads the user's own WirePlumber configuration.

## Explicit targets

While routing is on (armed, gate registered, not bypassed), a playback
stream may be linked **only to the gate**. A stream whose requested target
is another output is **held silent**. This covers ALSA and Bluetooth
devices, null, loopback and filter-chain sinks, and the AirPlay/RAOP sink.
- Its requested target is never replaced, and any direct link it already
  had is removed.
- It is listed in status (`held_streams`) and in the GUI: "N streams held
  silent: they target …".

A held stream plays again in any of these cases:
- it is moved to the default output (or to no specific output);
- you bypass CiAYN;
- you stop routing.

A requested target that **is** the gate's destination (the current default
output) is resolved to the gate. Such a stream is processed and still ends
up on the device it asked for. This is the common case of PulseAudio clients
that remember the default device. If the default output changes, streams
that requested the old default are held.

## Safety states

`ciayn-routing status --json` reports `safety`:

| safety | meaning | audio |
|---|---|---|
| `off` | routing off | direct, unprocessed (your choice) |
| `arming` | enable in progress (E1–E3) | muted |
| `starting` | engine not ready yet (readiness R1–R4 not met) | muted |
| `ready-idle` | ready, nothing playing | (nothing to play) |
| `processing` | guard effective, engine latch open | **processed** |
| `bypassed` | explicit bypass | direct, unprocessed (your choice) |
| `failed` | a step or the engine failed (`failure {step, detail}`) | muted |
| `guard-lost` | the guard is not effective in the running WirePlumber | muted |
| `stopping` | an explicit disable in progress | muted, then direct |
| `unavailable` | PipeWire is not reachable | — |

`processing` requires all of these:
- the guard is effective;
- there is exactly one gate;
- the engine's control socket reports `processing` with
  `readiness.r4_latch_open`.

Held streams never change `processing`.

## Readiness and the output latch

The engine evaluates readiness on its main loop from its own registry view:
- **R1**: the capture stream is linked from the gate;
- **R2**: the output is linked to a real `Audio/Sink`, not the gate;
- **R3**: the bridge is prepared for the graph's rate;
- **R4**: the **output latch** is open.

The latch is RT-safe (atomics only) and sits after `process_frames`. It
outputs zeros until K = 2 consecutive processed, finite cycles at the
current preparation *generation* have been confirmed. It closes again in
three cases:
- a re-prepare (rate change) starts a new generation;
- a non-finite sample appears (counter `nonfinite`);
- the main loop clears R1 or R2.

Muted cycles are counted in `latch_muted`. `get_status` reports
`readiness {latch_engaged, r1_capture_linked, r2_output_linked, r3_prepared,
r4_latch_open, generation, hold_frames}`, and its `state` is `not_ready`
while the latch is engaged and closed (see `runtime-control.md`).

**Prepare at negotiation (M20).** The chain is prepared when the streams
negotiate their format (`param_changed`, main loop), at the graph clock's
rate. The streams request the graph rate, so that rate is taken from
`SPA_IO_Position`. Preparing then, before the stream starts, means the first
callback of a playback finds the chain ready: no `not_ready` cycle. If the
graph then runs at another rate, the audio thread reports it and the
existing path applies: `rate_mismatch`, a re-prepare, a new generation, R4.

**Startup hold (M20).** Until the latch has opened for the first time in
this engine:
- the confirming cycles still send zeros to the device;
- their processed output (after the chain and the finite check) is kept in
  a preallocated ring of (K + 1) × 8192 frames, 192 KB;
- when R4 opens, the device receives the ring and then the live output, in
  order.

So the start of the first sound is not lost. The cost is up to K quanta of
extra delay (at most 2048 samples, 42.7 ms, at 1024 / 48 kHz). That delay
is removed by skipping exact digital silence (L = R = 0.0), at most the
held amount; non-silent frames are never skipped.

The ring:
- never receives unprocessed input;
- is emptied, never released, on a non-finite cycle, a new generation, the
  output being disabled, a `not_ready` or `rate_mismatch` cycle, or a cycle
  too large for it (that cycle is then muted as before).

After the first opening, re-prepares while audio flows (reconfigure, preset
load, rate change) keep the plain mute, so latency in normal operation is
never changed. R4's opening rule is the same in both cases. Counters:
- `hold_cycles`;
- `hold_releases`;
- `hold_drained_frames`;
- `hold_discarded_frames`;
- `hold_overflow`.

**systemd notification.** The engine unit is `Type=notify`. The engine:
- sends `READY=1` once R1 ∧ R2 ∧ (R3 or no audio yet) hold;
- sends `STATUS=` lines on changes;
- sends `WATCHDOG=1` every `WatchdogSec/4` from the main loop (a stopped or
  hung engine is killed and restarted);
- sends `STOPPING=1` on shutdown.

It speaks the plain datagram protocol and does not link libsystemd.

## systemd units

`ciayn-routing enable` writes the units below. Session mode puts them in
`$XDG_RUNTIME_DIR/systemd/user` (gone at logout). Persistent mode
(`--persistent`) puts them in `~/.config/systemd/user` and enables them.

| Unit | Role |
|---|---|
| `ciayn-gate.service` | oneshot `ciayn-audio --gate ensure` (bounded connection retry, see above), `RemainAfterExit`, `TimeoutStartSec=40`; `BindsTo`/`After=pipewire.service`, `Before=wireplumber.service`; start limit 10 per 60 s; `OnFailure` notifier |
| `ciayn-audio.service` | the engine: `Type=notify`, `WatchdogSec=3`, `Requires`/`After` gate and WirePlumber, `PartOf=pipewire.service`, `Restart=always`, `RestartSec=1`, start limit 8 per 120 s, `RestartPreventExitStatus=3`, `TimeoutStartSec=30`, `OnFailure` notifier; after E4 it is wanted by `pipewire.service` (`--runtime` in session mode) so it returns after a PipeWire restart |
| `ciayn-audio-failed@.service` | the notifier: `notify-send` (critical: "audio muted"), else `logger` |
| `wireplumber.service.d/50-ciayn-gate-guard.conf` | the guarded profile, token and nonce; `Requires`/`After` the gate |

An isolated engine crash mutes audio for about 1.5 s; a hung engine
(`SIGSTOP`) for about 4.5 s, through the watchdog.

### Crash-loop limit and recovery

The engine unit allows **8 starts per 120 s** (`StartLimitIntervalSec=120`,
`StartLimitBurst=8`). This is intentional fail-closed protection: an engine
that keeps crashing is stopped instead of being restarted forever, and it is
not raised to make stress tests pass.

- **What counts.** Every engine start counts, including those caused by
  PipeWire. A PipeWire restart or crash costs the engine up to **two** starts:
  the engine exits with status 1 when it loses the server (`Restart=always`),
  and it is restarted with PipeWire (`PartOf=`). So more than about **4
  PipeWire restarts within 2 minutes** reach the limit, even if the engine
  itself is healthy.
- **What happens.** Routing becomes `failed`. Applications stay in the gate
  and are **muted**: they are never routed unprocessed. A critical desktop
  notification is shown, and `ciayn-routing status` shows `safety: failed`
  with `failure.step = engine` (`start-limit-hit`).
- **Measured** (`routing_safety.py` R5, private stack, persistent mode):
  20 PipeWire restarts about 3.5 s apart ended in `failed` after about 8,
  with 0 unprocessed blocks. The same 20 restarts 30 s apart
  (`RS_R5_GAP=30`) all recovered, each within 0.5 s.

**Recovery:**

1. Let PipeWire settle: no more restarts, `systemctl --user status
   pipewire.service` active.
2. Press **Retry** in the GUI, or run `ciayn-routing retry`. This resets the
   failed gate, engine and WirePlumber units (`reset-failed`) and re-arms
   routing through the same verified steps (gate, guard, engine readiness);
   audio stays muted until the engine is ready.
3. Or run `ciayn-routing disable` to turn CiAYN off and return to normal,
   unprocessed audio.
4. Check the result with `ciayn-routing status` or `ciayn-doctor`.

The gate unit has its own start limit (10 per 60 s) and a bounded connection
retry for a PipeWire that is not ready yet (see the gate above).

## Turning routing on and off

**Enable (E0–E4).** Each step is verified before the next. Any failure from
E2 on leaves applications **muted**, and the state becomes `failed` with the
step.

| Step | Action | On failure |
|---|---|---|
| E0 | `guard check` (and the guard is installed) | refused, nothing changed (`off`) |
| E1 | write the gate and engine units and the drop-in with a fresh nonce; `daemon-reload`; verify `ExecStart` and `Environment` | units removed, still `off` |
| E2 | one controlled `systemctl --user restart wireplumber.service`: the stock WirePlumber stops (its links go, so silence), the gate unit creates the gate while no WirePlumber runs, the guarded WirePlumber starts | `failed` (gate / guard activation), muted |
| E3 | exactly one valid gate; `ciayn-guard` armed with the matching nonce and owner PID; no stream linked anywhere but the gate | `failed`, muted |
| E4 | start the engine (`Type=notify`, up to 30 s) and enable it for PipeWire restarts | engine stopped, `failed`, muted |

From the start of E2 until you disable routing, no application is linked to
anything but the gate. Audio before E2 is the explicit `off` state.

**Disable.** The steps run in this order:
1. record `stopping`;
2. stop the engine (silence);
3. `disarm=1`, so applications are routed directly at once;
4. remove the WirePlumber drop-in and `daemon-reload`, so WirePlumber no
   longer requires the gate unit;
5. stop the gate unit and remove the gate;
6. remove the units and the state; `daemon-reload`.

A guarded WirePlumber that confirmed disarming keeps running (same process,
no second dropout). One that is not running, for example after a failure, is
started with the stock profile. One that did not confirm disarming is
restarted with the stock profile; it would otherwise hold every stream.

Step 4 must come before step 5. The drop-in's `Requires=` on the gate unit
would otherwise make systemd stop WirePlumber together with the gate unit.
Until the M19 follow-up, every disable restarted WirePlumber that way. The
ported M14 GUI live test found this. FakeWorld now models the stop
propagation, and `routing_safety` R1 checks that WirePlumber keeps its PID
across disable.

**Retry** resets the units' failure state and runs E1–E4 again, with the
same mode and preset and a fresh nonce.

**Restart** (`restart --preset P`) restarts the engine only. Applications
are muted meanwhile, never unprocessed.

**Bypass** (`bypass on|off`) is the explicit choice to play unprocessed
while the engine keeps running. It uses the `filters` metadata;
`filter.smart.disabled` on the gate.

## `tools/ciayn-routing`

```
ciayn-routing status [--json]
ciayn-routing guard check|install [--replace]|uninstall|status [--json]
ciayn-routing enable [--persistent] [--preset P] [--preset-dir DIR]
ciayn-routing retry | disable | restart [--preset P] | bypass on|off
ciayn-routing preset-info [--preset P] [--rate HZ] [--values JSON]
```

Testing only: `--test-units ciayn-test-…` and `--test-runtime DIR` drive a
private PipeWire + WirePlumber; units are named `ciayn-test-*`. `--home DIR`
gives an isolated HOME, with no systemctl and no PipeWire at all. The M13
`install` command is retired (`tools/ciayn-install`); `uninstall` still
removes a Milestone 13 installation.

## Manual recovery

If CiAYN cannot be reached or something is left behind:

```sh
ciayn-routing disable                       # the normal way back to direct audio
# by hand, if the tool is gone (in this order):
rm -f "$XDG_RUNTIME_DIR"/systemd/user/wireplumber.service.d/50-ciayn-gate-guard.conf \
      ~/.config/systemd/user/wireplumber.service.d/50-ciayn-gate-guard.conf
systemctl --user daemon-reload                  # WirePlumber no longer requires the gate unit
systemctl --user stop ciayn-audio.service       # the engine first: it would recreate the gate
systemctl --user stop ciayn-gate.service
systemctl --user disable ciayn-audio.service ciayn-gate.service   # persistent mode only
systemctl --user restart wireplumber.service    # back to the stock profile
~/.local/lib/ciayn/current/bin/ciayn-audio --gate remove   # the lingering gate node
```

Order matters:
- **Drop-in first.** While it is loaded, WirePlumber requires the gate unit,
  so stopping the gate unit would stop WirePlumber too.
- **Engine before the gate.** A running engine ensures its gate again
  (`--smart`). The stock WirePlumber treats that gate as an ordinary smart
  filter, so applications would keep playing through CiAYN without the
  guard (`status`: `guard-lost`). The M20 rehearsal found this with the
  earlier version of these steps, which did not stop the units.
- **Persistent mode.** `disable` keeps the units from starting again at the
  next login. In session mode, the units disappear at logout anyway.

The guard files are inert while the drop-in is absent. To remove them, run
`ciayn-routing guard uninstall`; it restores any file it set aside.

## Validation

All live tests run on a **private** PipeWire + WirePlumber:
- their own runtime, config and state directories;
- `ciayn-test-*` user units in the runtime unit directory.

They use self-recording sinks and a link monitor. The real session, the real
`~/.config/wireplumber` and the default output are never used. Every run
checks that the real `wireplumber.service` MainPID is unchanged and that no
`ciayn-test-*` unit is left.

The evidence is three-way:
- `pw-link -m` link creations;
- WirePlumber's own link log;
- 10 ms blocks recorded on the default *and* an alternative output.

The test signal is L ≠ R, and the engine runs a mono test preset, so any
non-mono block is unprocessed. pw-cat writes its file in 8 KiB chunks, so
windows that start in the explicit `off` state allow raw blocks only as a
prefix of at most one chunk (5 blocks), and none after it.

| Suite | What it covers |
|---|---|
| `tests/live/guard_safety.py` (G0–G14) | the guard itself, with a stand-in engine: load, hook order, 50 WirePlumber and 25+25 PipeWire restarts, first start, gate/hook failures, CiAYN off identical to stock, bypass/disarm, explicit targets (initial, moved, `dont-reconnect`, default change, after bypass), negative controls |
| `tests/live/gate_topology.py` (L1–L12) | the gate with the real engine: identity, dedupe, engine SIGKILL ×10, guarded restarts; L12: `--gate ensure` before PipeWire is up waits (bounded retry) and creates one valid gate, never-starting PipeWire fails within the ~10 s budget, a genuine failure (`--hooks-engine`) fails after one attempt |
| `tests/live/routing_safety.py` (R1–R12) | the product (`ciayn-routing` + real engine), both modes: enable ×5/×3 from a running stock WirePlumber, SIGKILL ×5, SIGTERM ×3, SIGSTOP ×2 (watchdog), crash loop → failed → retry, WirePlumber and PipeWire restarts (R5 also checks that WirePlumber and the engine become active only after the gate unit; `RS_R5_RUNS` / `RS_R5_GAP` for longer, paced series), output removed and re-added, rate change, second instance, bypass, readiness faults (NaN output, blocked output, prepare failure, no READY), held explicit stream, status never `processing` early |
| `tests/gui/live_gui_lifecycle.py` | the GUI on the private stack: guard dialog, first-start confirmation, Enable, Bypass, Resume, Stop |
| `tests/live/validation_private.py` (A, M, B, C, D) | phases A, M, B, C and D of `tools/routing_validation.py` (M13), ported: bit-exact neutral (delay 751 + k·quantum), demo, ceiling, ProcessLatency, second instance, bypass P→D→P with no gap ≥ 100 ms, relink, mono / 5.1 channel mapping, default following, device removed / returned, continuity < 250 ms and overlap < 50 ms, `ciayn-routing` status / single instance / engine SIGKILL → systemd restart / bypass / disable; D: PipeWire server killed under the engine → exit 1 (private PipeWire unit and runtime directory; WirePlumber runs, since the engine needs its gate) |
| `tests/gui/live_gui_{routing,controls,presets,transfer}.py` | the M14, M16, M17 and M18 GUI tests with their audio measurements, on the private stack |
| `tests/live/run_private.py` | runs `tools/pipewire_validation.py` (M12) and `tools/control_validation.py` (M15, including smart mode) unchanged against a private PipeWire + WirePlumber |
| `tests/tools/{ciayn_routing,guard_lifecycle}_test.py` | E-step failures, retry, disable order, safety mapping, units, guard file lifecycle (FakeWorld, temporary HOME) |

The ported M13–M18 tests keep every measurement and threshold. Where M19
changed the behaviour, the assertion is inverted to the fail-closed one,
never dropped:

| M13–M18 assertion | Since M19 |
|---|---|
| engine stopped or killed → player linked directly to the output | player stays in the gate (no direct link; positive control: links into the gate seen) and the outputs are exactly silent until the engine is back |
| continuity: no gap ≥ 250 ms over the whole run | the muted stop / crash windows are cut out and asserted silent; the 250 ms limit applies everywhere else |
| clean shutdown → CiAYN's nodes removed | the engine's nodes removed, the lingering gate kept (exactly one) until it is removed |
| bypass metadata dropped when CiAYN stops | dropped when its subject, the gate, is removed |
| transient unit restricted with `--target-sink` | `ciayn-routing enable` on the private stack, whose default output is the test sink |
| real default-nodes state file restored | the private WirePlumber keeps no state; the real one is checked unchanged |
| phase D: minimal daemon without a session manager, real `XDG_RUNTIME_DIR` | the rig's private PipeWire and WirePlumber, private runtime directory; log line `Capture (gate monitor) stream` (was `Capture (sink) stream`) |
| transfer restart: unprocessed audio for ~50 ms allowed | no unprocessed block anywhere in the restart |

`tools/routing_validation.py` itself runs nothing since M19: every phase
(A, M, B, C and D) runs from `tests/live/validation_private.py`, and the old
entry point names it without querying the real session.

Results of the final M19 run are in the milestone report.
