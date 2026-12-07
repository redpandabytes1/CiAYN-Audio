# M20 P0 report: preflight, private rehearsal, regression

Date: 2026-12-06 (closure completed 2026-12-07). Base commit: `d19ce31` (M19). No real-session action was
taken: no install, no guard, no routing, no restart, no default or clock
change. No A-step was used.

## Preflight (read-only, `tests/real/preflight.py`)

| Item | Result |
|---|---|
| PipeWire / WirePlumber | 1.6.12 / 0.5.19 (supported). PIDs 3758 / 3761 / 4162 were unchanged from start to end. |
| Graph clock | 48000 Hz; allowed rates `[ 48000 ]`; force-rate 0; quantum 1024 |
| Speakers `alsa_output.pci-0000_00_1f.3.analog-stereo` | EnumFormat 44100–48000. The ALC257 analog DACs offer 44.1 and 48 kHz only; 96 kHz exists only on S/PDIF and HDMI. |
| Earbuds `bluez_output.<earbuds>.1` | EnumFormat **48000 only**, so the rate rule refuses 44.1 kHz on Bluetooth |
| Default output | No configured default. The effective default was the speakers until the earbuds connected (14:45:50, a device event); it has been the earbuds since then. |
| CiAYN | Not installed: no guard, units, drop-ins or runtime files; no `~/.config/CiAYN` |
| Conflicts / power | No patchbay or effect tools; on AC; governor `powersave`; profile `balanced`; `ciayn-doctor` rc 0 |

## Private rehearsal (`tests/real/rehearsal.py`, release build)

Result: **119/119 checks passed in two consecutive runs** after the P0
closure. Before the closure, the result was 118/119: the real-session guard
of section C tripped on the user's own WirePlumber state writes (Closure 1).

- **Cycles C1–C3**
  - Each cycle: dead-man timer armed, then enable.
  - Enable reached processing in 0.75–0.9 s, with exactly one controlled
    WirePlumber restart (journal); PipeWire was not restarted.
  - The guard was armed and effective; the default output was unchanged.
  - Fail-closed windows (steady, bypass on/off, engine restart): 0 raw
    blocks and 0 raw links.
  - Disable: direct audio in about 1.1 s, with the **same WirePlumber
    PID**, the guard disarmed, and no drop-in, gate or CiAYN node left.
- **Accuracy**
  - Neutral is bit-exact (max error 0.0).
  - Added latency is exactly 751 samples (1775 processing vs 1024 bypass).
  - Demo holds a −1.0 dBFS output peak with a −0.4 dBFS input.
- **Performance:** engine CPU below 5 % of one core; BUSY below 25 % of the
  quantum; 0 pw-top errors; invalid / nonfinite / rate_mismatch counters 0.
- **BT-like device:** default switch, removal while it was the default, and
  return all gave 0 raw. The default was restored by deleting the
  configured key.
- **Rate**
  - 44100 was negotiated (device `Format`), the engine re-prepared at 44100,
    and the settings were restored exactly.
  - Negative: on a 48000-only device the rule refuses 96000. Forced anyway
    (private only), the device stayed at 48000, the harness reported "not
    negotiated", and the settings were reverted.
- **Applications**
  - pw-play, pw-cat and aplay (ALSA plugin) go into the gate only, with
    processed output only.
  - An explicit-target stream is held and silent.
  - After disable, every client is direct.
- **Abort rule:** a manual `pw-link` around CiAYN (the M19 known limitation)
  was detected as raw. `status` reports "duplicate path" but `safety`
  stays `processing`. Level 1 recovery then passed.
- **Recovery ladder**
  - L0: the dead-man timer fired and disabled routing without a WirePlumber
    restart.
  - L1: plain disable passed in every cycle.
  - L2: passes with the corrected procedure (Finding 1).
  - L3: disable and guard uninstall passed; an isolated `ciayn-install`
    install / verify / uninstall left only the user's presets,
    byte-identical.
  - L4: a simulated logout left a stock WirePlumber, inert guard files and
    direct audio.
- **Listening tool:** loudness matched (demo +1.44 dB, attenuated); blind
  trials; no preset written; original preset restored.
- **Approval gate:** without approvals, all 10 real-session actions are
  refused before anything runs. A3 does not imply A6. AirPlay is refused
  even when listed.

## Findings

1. **The M19 manual recovery was wrong.** It did not stop the units, so the
   running engine recreated the gate, and the stock WirePlumber routed
   applications through it without the guard (`guard-lost`). Corrected in
   `system-routing.md`:
   1. drop-in;
   2. daemon-reload;
   3. stop the engine;
   4. stop the gate;
   5. disable the units (persistent mode only);
   6. restart WirePlumber;
   7. `--gate remove`.

   The corrected sequence was verified on the private stack.
2. **`clock.force-rate` overrides `clock.allowed-rates`.** Negotiation is
   judged by the device's own `Format` rate, and a rate is forced only if
   the device's EnumFormat offers it.
3. **Link onsets are made port by port.** Blocks are classified on the
   samples where both channels carry audio. Genuine unprocessed audio is
   still detected (synthetic self-test, and the manual-link abort test).

## P0 closure

### Closure 1: WirePlumber state files and the semantic real-session guard

**Cause.** The user's real WirePlumber (PID 3761 throughout) rewrites
`~/.local/state/wireplumber` during normal use. The P0 guards hashed these
files, so they failed although no test touched the real session.

Measured from the 15:07 snapshots against the files later that day:
- `stream-properties`: two entries re-serialised with a different JSON key
  order (Brave, the Notification role), with identical values;
- `default-routes`: the earbuds' output volume (0.182 → 0.184 → 0.089 →
  0.059 over the day) and input mute changed. Their a2dp profile gained, then
  lost, `headset-input` as the earbuds connected and left;
- the effective default output followed the earbuds (configured default:
  none throughout).

**Fix.** `tests/live/wp_state.py` (new) parses the GKeyFile/JSON content and
classifies each difference:
- **accounted** (printed, not a failure):
  - volume, mute or latency-offset fields of an existing entry;
  - routes or profiles of a hardware card present at the start or the end;
  - an effective-default change between real hardware outputs with the
    configured default unchanged;
- **unexpected**: everything else, including:
  - new or removed entries;
  - new files (`default-nodes`);
  - other field changes;
  - unparseable content;
  - anything naming CiAYN or a test tool.

Integration:
- `measure_rig.RealSessionGuard`, used by every M19 live suite through
  `Rig.close`, uses it for that directory and for the default output;
- `preflight.py --compare` uses it too;
- the other trees stay hash-exact.

Nothing in the real state directory was written, restored or deleted.

**Evidence**
- 18 new classifier checks in `ciayn_m20_tools_test`. Among them, unexpected:
  - a new `pw-play` entry;
  - a new entry of a user app;
  - a changed historical CiAYN entry;
  - a removed entry;
  - a channel-map change;
  - a garbled file;
  - a new `default-nodes` file;
  - a default output moved to a test node or to AirPlay;
  - a configured-default change.
- Real files, 15:07 snapshot vs end of closure: 0 unexpected, 2 accounted
  (earbud volume, mute). Recorded in
  `build/m20-evidence/2026-12-06/wp-state/real-1507-vs-now.json`.
- Every live suite in the closure regression reports "real session
  unchanged".

### Closure 2: `ciayn_restore_test` (d): a product bug and a starvation

The diagnostics added to (d) (failed restores and their error, restores
whose library is not the intended one, busy reads) found **two causes**.

1. **Product bug.** A restore failed with `io_error writing the safety
   snapshot failed: refusing to overwrite 'pre-restore-…-9a6d.ciayn-backup':
   File exists`. It happened 1 time in 200 runs under 8 parallel loops.
   - Safety-snapshot names have one-second resolution and a 2-byte random
     suffix, and are written `create_new`. Several restores in one second
     can draw a name that is taken.
   - Fix (`src/presets/restore.cpp`): on `EEXIST`, draw another name, up to
     16 attempts. An existing snapshot is still never overwritten.
   - New regression case: a fault hook (`faults.snapshot_name_taken`)
     forces taken names. After 3 collisions the restore completes under
     another name and the earlier snapshot is byte-identical. With no free
     name, the restore fails before changing anything.
2. **Scheduling starvation.** The P0 failure showed `old 569x, new 0x` in
   0.48 s. The reader thread stayed descheduled through the writer's whole
   burst of restores.
   - Fix: a handshake in the test. After each restore, the writer waits
     (bounded at 5 s) for a resolve that started after the restore finished
     and saw no other restore. The reader still polls continuously, so it
     still overlaps restores.
   - The original assertion is unchanged. A new check is added: every
     restored library is seen at least once (new ≥ 20, old ≥ 20; observed
     minimum 36 / 42), and a resolve with no concurrent restore never shows
     anything else.

**Evidence.** Under full `ctest -j16` plus 8 parallel loops of the test:
- before the fixes: 1 failure in 200 runs;
- after: 0 failures in 416 runs (release and debug), plus 0 in 4 full
  parallel CTest runs.

Side finding under that artificial overload, both checks kept unchanged:
- `ciayn_ctl_test` failed once ("oversized request line"). The server had
  not yet processed the closes of 7 clients when the next client connected,
  so it answered `busy`. The test now waits (bounded) until a slot is free.
- The GUI responsiveness check measured 106 ms against its 100 ms limit,
  with all 16 threads saturated; it was left unchanged.

### Closure 3: `gui_controls` startup dropout: a genuine CiAYN startup mute, fixed

**Diagnosis.** New probe: `tests/real/startup_probe.py`. Each trial records:
- one 6-channel recording timeline with taps on the player, the gate monitor
  (what CiAYN received) and the test-sink monitor (what CiAYN produced);
- each tap mapped exactly to the signal's sample index;
- the engine counter deltas per trial.

Before the fix, 20 trials per configuration, release build:

| Configuration | Result |
|---|---|
| A: no CiAYN, player → sink | 20/20 complete from signal sample 0 |
| B: engine just (re)started, player starts the graph (the `gui_controls` order) | 20/20 output starts late: signal index 273 (3×), 1297 (8×) or 2321 (9×) is the first sample out, although the gate received every sample from index 0 |
| C: engine just (re)started, graph already running before the player | 20/20 complete from sample 0 |
| D: warm start (the engine had played before) | 20/20 complete from sample 0 |

In every B trial, the first output index equals **(not_ready + latch_muted)
× 1024 − 1775** exactly. Neither recorder alignment nor PipeWire caused the
gap. On the first playback after the engine starts, when that playback also
starts the graph, CiAYN output silence for audio it had already received,
for two reasons:
- **(a) lazy prepare:** the chain was prepared only after the first callback
  had reported the graph rate, on the 50 ms main-loop timer: 0–3 `not_ready`
  quanta;
- **(b) the R4 latch confirmation:** 2 quanta whose verified, processed
  output was replaced by zeros.

The loss was 273–3345 samples (6–70 ms) of the first sound. It was always
silence, never raw audio.

**Fix, without changing R4.**
1. **Prepare at negotiation** (`apps/ciayn_pipewire/smart_filter.cpp`,
   `param_changed`). When the streams negotiate their format, which happens
   on the main loop before the stream starts:
   - the bridge is given the graph clock's rate (`SPA_IO_Position`; the
     streams request the graph rate, so the format itself carries none);
   - the bridge is prepared immediately.

   The first callback then finds the chain ready: `not_ready` = 0. A graph
   that then runs at another rate takes the existing path: `rate_mismatch`,
   a re-prepare, a new generation, R4.
2. **Startup R4 hold** (`StereoBridge::apply_latch`). Until the latch has
   opened for the first time in the engine:
   - the confirming cycles still send zeros to the device;
   - their processed, finite output is kept in a preallocated ring of
     (K + 1) × 8192 frames (192 KB; audio-thread only; no allocation, lock
     or I/O);
   - when R4 opens, by its unchanged rule (2 consecutive processed, finite,
     enabled cycles of the current generation), the ring and then the live
     output are emitted in order;
   - the extra delay this causes is drained by skipping exact digital
     silence only (L = R = 0.0), never audio content.

   The ring:
   - never receives unprocessed input;
   - is emptied, never released, on a non-finite cycle, a new generation,
     the output being disabled, `not_ready` or `rate_mismatch`, `stop()`, or
     a cycle too large for it (that cycle is muted as before).

   Status gains `readiness.hold_frames` and the counters `hold_cycles`,
   `hold_releases`, `hold_drained_frames`, `hold_discarded_frames` and
   `hold_overflow`.
3. **Startup only.** In a first version the hold also applied to re-prepares
   while audio flowed. After a preset load (a reconfigure), the demo preset
   output is never exactly silent, so the extra delay did not drain. In
   `gui_controls` runs 2 and 3 of 10, the preset step measured an output
   delay of 1631 → 3583 samples (+1952, expected +144); evidence
   `build/m20-evidence/2026-12-06/gui-controls-hold/`. The hold is now
   limited to the first opening. Later re-prepares keep the plain R4 mute,
   so latency in normal operation never changes.

| Real-time contract | Before | After |
|---|---|---|
| Allocation, locks, I/O in the audio thread | none | none |
| Work per cycle, steady state | process + finite check | the same + one branch |
| Work per cycle while holding or draining | — | + copies of ≤ 3 quanta and a scan of ≤ the held frames (bounded) |
| R4 open condition | K = 2 verified cycles of the current generation | unchanged |
| What can reach the device | processed output of the verified generation | the same, from the ring or directly; never raw input; nothing discarded or from an older generation |
| Latency after a re-prepare while playing | DSP + quantum | unchanged (plain mute, no hold) |
| Startup latency | — (the start of the sound was lost) | + up to 2 quanta until the first exact silence |
| Memory | — | + 192 KB |

**Results on the final build:**

| Check | Result |
|---|---|
| `ciayn_output_latch_test`, release and debug | pass: the existing R4 checks are unchanged; the new hold checks cover eager prepare (0 `not_ready`), release bit-exact against an unlatched reference, order, drain, NaN while holding and while draining, output disabled, rate change (re-prepare + 2 muted cycles), stop, overflow, silent start, never raw, a re-prepare while playing (plain mute, no hold), RT safety |
| Startup probe, 20 trials × 5 configurations (E: routing enabled while a player is already playing) | **100/100 complete**: 0 CiAYN-attributed gaps; every trial reaches the end of the signal; `not_ready` 0, `hold_discarded_frames` 0, `hold_overflow` 0, `nonfinite` 0, `rate_mismatch` 0 in all 100 |
| Extra startup delay (sink vs gate, minus the DSP 751) | B: 273 samples (5.7 ms), 20/20. E: 1297 (13×) or 2048 (7×) samples (27–43 ms). C, D: 0 |
| Drain | B: 1024 frames per trial; E: 2048; the hold always reached 0 |
| `gui_controls`, threshold unchanged | **10/10 release, 5/5 debug**; also passing in the regression |
| NaN fault (hooks build, `CIAYN_TEST_FAULT=nan-output`, `routing_safety` R11, audio playing) | pass: 0 raw, 0 processed output; the latch never opened |
| Rate change, engine restart | rehearsal RATE and C sections pass (2 × 119/119) |

Evidence:
- `build/m20-evidence/2026-12-06/startup-probe-final2-release/` and its
  `.log`;
- `build/m20-evidence/2026-12-06/gui-controls-hold2/`.

**Remaining limitation (documented, by design).** After a start whose first
quanta carry sound, the output runs up to 2 quanta (≤ 42.7 ms at
1024 / 48 kHz) later than the steady-state latency. This lasts until the
first stretch of exact digital silence of that length. Continuous material
without exact silence keeps the extra delay until it ends. Steady-state
latency, re-prepares and all later playback are unchanged.

## Disk-quota incident during the final runs (resolved)

The first final run (20:22–20:41) exhausted the `/tmp` quota (EDQUOT).
Earlier work directories with recordings were the cause.
- Its regression steps failed with "Disk quota exceeded".
- Its teardowns could not run: 2 private stacks were orphaned, and 51
  `ciayn-test-*` unit entries were left in `/run/user/1000/systemd/user`.

None of its results are used here. Its probe directory
`startup-probe-final-release` is kept but not used for the verdict.

With the user's approval, scoped to an exact list:
- 37 temporary directories were deleted: old regression, probe, GUI-test
  and private-session directories;
- the 4 orphaned `ciayn-test-*` units were stopped;
- the 51 unit entries were verified, then deleted one by one:
  - all directly in that directory, named `ciayn-test-*`, uid 1000, mtime
    20:36–20:41, none loaded or in use;
  - directories held only the expected guard drop-in or symlinks to
    sibling test units;
  - no recursive delete; symlinks removed, never their targets;
  - followed by `systemctl --user daemon-reload` and no service restart.

Builds, the venv, evidence and user data were not touched. The regression
work directory now lives in `build/m20-work/`, on the repository volume.

## Regression (final build: release, GUI on, hooks off; private stacks)

Script `regress-m20e.sh`, 21:02–21:39, logs in `build/m20-work/regress-m20e/`.
The three steps that failed only on the incident leftovers were rerun after
the cleanup: `build/m20-work/regress-m20e-rerun/`.

**Reproducibility limitation.** `regress-m20e.sh` was a session-local driver
in a temporary directory, not part of the repository. A reboot on
2026-12-07 erased that directory, which was in RAM. Also lost: the private
hooks and DSP builds and the Python venv used by the live suites.

What remains:
- the step list above;
- the per-step logs in `build/m20-work/regress-m20e/` and `…-rerun/`
  (git-ignored, local only);
- every suite it ran, all in the repository: `ctest`, `tests/live/*`,
  `tests/gui/*`, `tests/real/rehearsal.py`, `tests/real/preflight.py`.

The driver itself (the order, the flags and the per-step real-session
snapshot) must be recreated before the regression can be repeated exactly.
A repository-tracked driver is left for a later commit.

Real PIDs were 3761 / 3758 / 4162 after every step, with no CiAYN runtime
files, test units or real-graph CiAYN nodes, and force-rate 0.

| Suite | Result |
|---|---|
| ctest release `-j16` ×3, serial ×1 (51 tests) | pass (100 %) |
| ctest debug, DSP (40) | pass |
| install-check-isolated | pass |
| guard_safety | first run 63/64: the only failure was "no ciayn-test-* units or unit files left" (the incident leftovers). **Rerun: 64/64** |
| gate_topology (stand-in; engine + hooks) | pass |
| routing_safety | first run 49/50: the only failure was "no ciayn-test-* units left" (the incident leftovers). **Rerun: 50/50**, including R11 `nan-output` |
| GUI lifecycle ×3, routing, controls, presets, transfer | pass |
| validation_private ×3, control_validation, pipewire_validation, retired pointer | pass |
| `ciayn_m20_tools_test` (46 checks, in ctest) | pass |
| rehearsal ×2 | **119/119 both** |
| `preflight --compare baseline-p0-closure.json` | first run: blocked by the leftovers. **Rerun: no changes**; 2 accounted WirePlumber state changes (`build/m20-evidence/preflight-p0-hold-final.json`) |

## Final real-session state (read-only)

| Item | Value |
|---|---|
| Services | pipewire 3758, wireplumber 3761, pipewire-pulse 4162 (unchanged since the P0 start) |
| Default output | effective `alsa_output.pci-0000_00_1f.3.analog-stereo`, configured none (as at the P0 start) |
| Clock | allowed `[ 48000 ]`, force-rate 0 |
| `~/.config/wireplumber`, `~/.config/CiAYN`, `~/.config/systemd/user` | unchanged (`wireplumber` and `CiAYN` absent) |
| `~/.local/state/wireplumber` | 0 unexpected changes; 2 accounted: the built-in mic's mute (True → False) and the speaker card's route entry, both the user's own activity |
| Runtime, units, graph | no `ciayn*` in `/run/user/1000` or its `systemd/user`; no `ciayn*` unit loaded; no CiAYN node |
| `preflight --compare baseline-p0-closure.json` | no changes |

## Open

- P0 is complete: all three closure issues are fixed and the regression is
  green on the final build.
- Next is **A1** (the real installation), which needs its own explicit
  approval.
- The M20 regression driver is not in the repository (see the
  reproducibility limitation above).
- The real-session PIDs changed with the reboot (now 4109 / 4105 / 4497),
  so A1 needs a fresh read-only preflight baseline.
