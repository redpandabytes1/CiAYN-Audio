# M20: real-device validation procedure

This document belongs to Milestone 20: real-device validation and release v1.
It describes how CiAYN is validated on real hardware: the built-in speakers
and Bluetooth earbuds of the development laptop. Every step that changes the
real audio session needs the user's explicit approval of its **A-step**:

| Step | What it allows |
|---|---|
| A1 | the real installation (`ciayn-install install`) |
| A2 | the gate guard installation (`ciayn-routing guard install`) |
| A3 | enable / bypass / restart / disable cycles in session mode, with the dead-man timer |
| A4 | audible test signals, monitor recordings and listening sessions on approved sinks |
| A5 | Bluetooth tests and temporary default-output switches |
| A6 | a graph-rate change to 44100 Hz (only if the rate rule holds) |
| A7 | soak windows with routing on |
| A8 | the install lifecycle: upgrade, rollback, uninstall, reinstall |
| A9 | the version bump, release documents and M20 commits |
| A10 | the local `v1.0.0` tag and the release tarball |

Approvals are separate. One never implies another.

## Tools (`tests/real/`)

| Tool | Purpose | Changes the real session? |
|---|---|---|
| `preflight.py` | Read-only snapshot. `--compare BASELINE` reports every change. | never |
| `harness.py` | Measurements: activation, disable, accuracy and latency, fail-closed windows, sampler, rate change, dead-man timer. | only with `--real --approved A<n>`, per action |
| `listen.py` | Blind A/B/X with loudness matching and ratings, written to `subjective.json`. | only with `--real --approved A4` |
| `rehearsal.py` | The whole procedure on private stacks (P0). | never |
| `startup_probe.py` | Attributes a silent start of playback: PipeWire, recorder alignment or CiAYN (taps on the player, the gate monitor and the sink monitor; engine counters). Private stack. | never |
| `m20_common.py` | Rules shared by the tools. | — |

The rules in `m20_common.py`:
- **Approval gate.** `require_step` refuses any real action whose step was
  not approved.
- **Sink allow-list.** Test audio is only played on ALSA or Bluetooth
  outputs named on the command line. AirPlay/RAOP, network, virtual and
  CiAYN sinks are refused even when listed. Players never pick a target:
  they follow the default output, which must be on the list.
- **Level cap.** Test signals peak at −20 dBFS or below.
- **Rate rule.** A graph rate is forced only if all of these hold:
  - the device's EnumFormat offers it;
  - the private rehearsal passed;
  - A6 is approved.

  `clock.force-rate` is **not** limited by `clock.allowed-rates`; this was
  measured in P0. So this rule is the only protection against an
  unsupported rate. Negotiation is judged by the device node's own `Format`
  rate, not the graph rate: a device that cannot follow keeps its rate and
  PipeWire resamples, also measured in P0.

**Real-session guard.** Every private-stack run snapshots the real session
before and after (`measure_rig.RealSessionGuard`; `preflight.py --compare`):
- service PIDs; the effective and configured default output;
- `~/.config/{wireplumber,CiAYN,systemd/user}`, compared hash-exact;
- CiAYN runtime files and graph nodes.

`~/.local/state/wireplumber` is compared **semantically**
(`tests/live/wp_state.py`), because the user's real WirePlumber rewrites it
during normal use (JSON key order, volumes). Each difference is either:
- **accounted** (printed, not a failure):
  - volume, mute or latency-offset fields of an existing entry;
  - routes or profiles of a hardware card present in the real graph;
  - an effective-default change between real hardware outputs with the
    configured default unchanged;
- **unexpected** (a failure): anything else, including any new
  stream-properties entry, a removed entry, a new file such as
  `default-nodes`, unparseable content, or anything naming CiAYN or a test
  tool.

Evidence goes to `build/m20-evidence/<date>/`, which git ignores:
- JSON check records;
- `.f32` recordings;
- `sampler-*.jsonl`.

Monitor recordings capture whatever plays on the recorded sink. Close other
applications before measuring; the evidence stays local.

### Raw-audio classification

The fail-closed evidence uses a **mono** test preset (`surround.width = 0`)
and an L ≠ R player (480 Hz left, 750 Hz right, −21 dBFS). Each 10 ms block
of a sink monitor is classified:

- **silent** — both channels below −80 dBFS;
- **processed** — L == R on every sample;
- **partial** — processed audio while only one of the two port links
  exists. Links are made port by port, so at a link onset the second
  channel starts mid-block. Wherever both channels carry audio they are
  equal, and the one-channel part is not a pure player tone;
- **raw** — unprocessed: L ≠ R on samples where both channels carry audio,
  or a single channel carrying exactly one of the player's tones.

In addition to the blocks, the harness counts:
- link creations from the player to anything but the gate (`pw-link -m`,
  line-buffered);
- a 100 ms graph poll of the player's links.

## Recovery card

Keep this open in a terminal during every real session.

| Level | Action | Result |
|---|---|---|
| 0 | The dead-man timer `ciayn-m20-deadman` fires: `ciayn-routing disable` | direct audio; WirePlumber not restarted |
| 1 | GUI **Stop routing**, or `ciayn-routing disable` | direct audio within about 1–2 s; WirePlumber keeps running, disarmed and inert, and uses the stock profile from its next start |
| 2 | Manual recovery, the commands below | the stock profile, no CiAYN process |
| 3 | `ciayn-install uninstall --disable-routing`, then `ciayn-routing guard uninstall` if needed | no CiAYN files; `~/.config/CiAYN` kept |
| 4 | Log out and back in, or reboot | session-mode units and runtime state are gone; the guard files are inert |

```sh
# Level 0/1
ciayn-routing disable
systemctl --user stop ciayn-m20-deadman.timer      # cancel the dead-man timer only after checks passed

# Level 2 (if the tool is gone) - in this order
rm -f "$XDG_RUNTIME_DIR"/systemd/user/wireplumber.service.d/50-ciayn-gate-guard.conf \
      ~/.config/systemd/user/wireplumber.service.d/50-ciayn-gate-guard.conf
systemctl --user daemon-reload
systemctl --user stop ciayn-audio.service
systemctl --user stop ciayn-gate.service
systemctl --user disable ciayn-audio.service ciayn-gate.service   # persistent mode only
systemctl --user restart wireplumber.service
~/.local/lib/ciayn/current/bin/ciayn-audio --gate remove

# Level 3
ciayn-install uninstall --disable-routing
ciayn-routing guard uninstall

# Default output, if a Bluetooth test left one configured (baseline: none configured)
pw-metadata 0 -d default.configured.audio.sink

# Clock settings, if a rate test was interrupted (baseline: [ 48000 ], 0)
pw-metadata -n settings 0 clock.force-rate 0
pw-metadata -n settings 0 clock.allowed-rates "[ 48000 ]"
```

**Abort rules.** If any of these happens, go to level 1 at once, then stop
and report:
- a raw block or raw link while routing is on and not bypassed;
- unexpected muting longer than 10 s;
- an unexpected PipeWire or WirePlumber restart or start. A WirePlumber
  start during `disable` counts: it means one of disable's fallbacks ran;
- sustained xruns;
- `ciayn-doctor` errors;
- any data-tree change outside the step's approved list;
- the user says stop.

## P0 results

See `m20-p0-report.md`.
