# CiAYN Audio

**CiAYN — CiYAN Is All You Need.**

An independent, cross-platform audio enhancement application.

## Development direction

- C++20 audio processing core
- PipeWire integration on Linux
- Qt6 application interface
- Independent digital signal processing implementations
- Real-time-safe audio processing architecture
- Windows audio backend planned for a later phase

## Mandatory audio effects

1. Master Limiter
2. FIR Equalizer
3. Differential Surround
4. Reverberation
5. Independently developed clarity enhancement

## Current status

**Version 1.2.0** (release prepared, not yet published): reverb dry up to 200 % and
surround width up to 5.0; the limiter fades out last when switched off
together with other effects. **Version 1.1.0**: an on/off switch for each
effect, limiter output gain and pan, surround delay, reverse, wet/dry mix
and low-pass. See [CHANGELOG.md](CHANGELOG.md), the
[1.2.0 release notes](docs/release/RELEASE-NOTES-1.2.0.md) (including the
[known issues](docs/release/RELEASE-NOTES-1.2.0.md#known-issues)), the
[1.1.0 release notes](docs/release/RELEASE-NOTES-1.1.0.md), the
[1.0.0 release notes](docs/release/RELEASE-NOTES-1.0.0.md) (including known
limitations), the [user guide](docs/user-guide.md) and the
real-device validation reports for
[1.0.0](docs/validation/m20-real-device-report.md) and
[1.2.0](docs/validation/1.2.0-real-device-report.md).

| Milestone | Result |
|---|---|
| Foundation | Project setup, PipeWire probe and native PipeWire filter prototype |
| DSP core | Independent DSP core: smoothing, gain, FIR equalizer, lookahead limiter, differential surround, algorithmic reverb, adaptive clarity enhancer, unified effect chain |
| M12 | `ciayn-audio`: the effect chain in a native PipeWire stereo filter |
| M13 | Opt-in system-wide routing as a WirePlumber smart filter, driven by `tools/ciayn-routing`. It never changes the default output. See [docs/architecture/system-routing.md](docs/architecture/system-routing.md). |
| M14 | `ciayn-audio-gui`: routing control (enable, stop, global bypass, preset) and read-only views of the five effects with their real values. See [docs/architecture/gui.md](docs/architecture/gui.md). |
| M15 | Runtime control: a local, user-only socket on the running `ciayn-audio` to query it and change DSP parameters and presets live, without restarting. It uses lock-free hand-over to the audio thread and honest `applied` / `superseded` acknowledgements. CLI: `tools/ciayn-ctl`. See [docs/architecture/runtime-control.md](docs/architecture/runtime-control.md). |
| M16 | The GUI's effect pages control the running engine live through the runtime-control API: every parameter, the EQ band editor, presets without a restart, a confirmation for changes that need a short reconfiguration, and the limiter's live gain reduction. Each change shows only what the engine reported (pending, applied, rejected, …). See [docs/architecture/gui.md](docs/architecture/gui.md#gui-v2-live-controls-milestone-16). |
| M18 | Preset import, export and backup: single-preset export and previewed import with explicit conflict rules, a checksummed whole-library backup, and a transactional restore (merge or replace, safety snapshot, crash recovery, every omission listed). The engine detects a preset replaced outside the GUI by itself. Long operations run in the background in the GUI. See [docs/architecture/presets.md](docs/architecture/presets.md#import-export-backup-and-restore-m18). |
| M19 | Fail-closed routing and user-local installation. While routing is on, applications are processed or silent, never played around CiAYN unprocessed (except by an explicit Bypass or Stop). This is enforced by a lingering *gate* sink, a WirePlumber gate guard hook (opt-in, user-level), engine readiness with an output latch, `sd_notify` / watchdog units, and safety states with Retry. `tools/ciayn-install` installs into a versioned `~/.local/lib/ciayn` with upgrade, rollback and uninstall; `tools/ciayn-doctor` diagnoses read-only. See [docs/architecture/system-routing.md](docs/architecture/system-routing.md) and [docs/architecture/installation.md](docs/architecture/installation.md). |
| M20 | Real-device validation on a Fedora laptop (built-in speakers, AAC Bluetooth earbuds) and release 1.0.0: startup-safe output (prepare at format negotiation, startup R4 hold), `ciayn-routing status` reports the engine's live preset, reproducible binaries, `--version` everywhere, GPL-3.0-or-later. See [docs/validation/m20-real-device-report.md](docs/validation/m20-real-device-report.md). |
| M17 | User presets: versioned JSON files in `~/.config/CiAYN/presets`, written atomically. They are loaded into the running engine as one complete configuration without a restart, and the *startup preset* is restored before the first audio cycle, including after a crash restart. Managed from the GUI's Presets card, `ciayn-presets` and `ciayn-ctl`. See [docs/architecture/presets.md](docs/architecture/presets.md). |

## Build instructions

| Build | CMake option | Needs | Produces |
|---|---|---|---|
| DSP only | (default) | A C++20 compiler | DSP library and tests, `ciayn-preset-info`, `ciayn-presets` |
| PipeWire backend | `-DCIAYN_BUILD_PIPEWIRE=ON` | `libpipewire-0.3` | Adds `ciayn-audio` and the probes |
| Desktop GUI | `-DCIAYN_BUILD_GUI=ON` | Qt ≥ 6.5 (Core, Gui, Network, Qml, Quick, QuickControls2, Test) | Adds `ciayn-audio-gui` |

```bash
# DSP only (no PipeWire, no Qt)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCIAYN_BUILD_PIPEWIRE=OFF -DCIAYN_BUILD_GUI=OFF
cmake --build build
ctest --test-dir build

# Everything: PipeWire backend and desktop GUI
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCIAYN_BUILD_PIPEWIRE=ON -DCIAYN_BUILD_GUI=ON
cmake --build build
ctest --test-dir build
```

The GUI tests run headless (`QT_QPA_PLATFORM=offscreen`). They include
qmllint, which fails on any warning.

## Getting the source

```bash
git clone https://github.com/redpandabytes1/CiAYN-Audio.git
cd CiAYN-Audio
```

Releases (source archive, Fedora 45 x86_64 binary bundle, checksums):
<https://github.com/redpandabytes1/CiAYN-Audio/releases>.

## Installation (M19)

The same steps as the [user guide](docs/user-guide.md#2-build-and-install):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCIAYN_BUILD_GUI=ON -DCIAYN_BUILD_PIPEWIRE=ON
cmake --build build -j"$(nproc)"
tools/ciayn-install check   --build build   # read-only: can this build be installed?
tools/ciayn-install install --build build   # ~/.local/lib/ciayn, launchers in ~/.local/bin, desktop entry
ciayn-doctor                                # read-only diagnosis
ciayn-install rollback | verify | uninstall # presets in ~/.config/CiAYN are always kept
```

Installing never enables routing and never installs the WirePlumber gate
guard. The GUI asks before installing the guard and before the first start.
See [docs/architecture/installation.md](docs/architecture/installation.md).

> **Known limitation.** Links made by hand with `pw-link`, qpwgraph, Helvum
> or any other tool that creates PipeWire links directly bypass CiAYN's
> gate guard. Such an application can play around CiAYN unprocessed while
> routing is on. Moves through WirePlumber (sound settings,
> `pactl move-sink-input`) are covered. Other limitations:
> - the guard supports WirePlumber 0.5.19 only;
> - every enable restarts WirePlumber once (Bluetooth may reconnect);
> - streams that target another specific output are held silent while
>   CiAYN is on.
>
> See [system-routing.md](docs/architecture/system-routing.md#known-limitations-read-first).

## Running

```bash
# Desktop GUI. Starts nothing by itself; closing it leaves routing as it is.
# While routing runs, its effect pages control the engine live (M16).
./build/bin/ciayn-audio-gui

# Command line
tools/ciayn-routing status
tools/ciayn-routing guard install                           # once: the WirePlumber gate guard (user files)
tools/ciayn-routing --binary build/bin/ciayn-audio enable   # the startup preset (default --preset startup)
tools/ciayn-routing retry                                   # after "failed" / "guard-lost" (audio stays muted)
tools/ciayn-routing bypass on
tools/ciayn-routing bypass off
tools/ciayn-routing disable
tools/ciayn-routing preset-info --preset demo

# Runtime control of the running engine (M15)
tools/ciayn-ctl status
tools/ciayn-ctl params
tools/ciayn-ctl --wait set limiter.ceiling_db=-3 surround.width=1.2
tools/ciayn-ctl --wait set equalizer.bands=1000:4:1,8000:-2:1.5
tools/ciayn-ctl --wait --allow-reconfigure set limiter.lookahead_ms=8
tools/ciayn-ctl --wait --allow-reconfigure preset demo

# User presets (M17)
build/bin/ciayn-presets list
build/bin/ciayn-presets duplicate demo --name "Late night"
build/bin/ciayn-presets startup set custom:<id>
tools/ciayn-ctl --wait preset "custom:Late night"
tools/ciayn-ctl save-as "My sound"
tools/ciayn-ctl delete "My sound" --startup-replacement neutral

# Import, export and backup (M18)
build/bin/ciayn-presets export "Late night" --output late-night.ciayn-preset.json
build/bin/ciayn-presets import late-night.ciayn-preset.json --dry-run
build/bin/ciayn-presets backup --output presets.ciayn-backup
build/bin/ciayn-presets verify-backup presets.ciayn-backup
build/bin/ciayn-presets restore presets.ciayn-backup --mode merge --dry-run
```

Changes made with `ciayn-ctl set` last until the engine stops unless they
are saved (`save-as`, or Save as… / Update in the GUI). Parameters that
change latency need `--allow-reconfigure`, which gives a short silent gap.

`enable` turns routing on until `disable` or logout. It restarts
WirePlumber once, and applications are muted for a moment.
`enable --persistent` keeps it on at every login; neither the GUI nor a
plain `enable` does this. While routing is on, audio is processed or muted:
- a crash or restart of the engine mutes it for about a second;
- a failure mutes it until `retry` or `disable`.

Repeated crashes stop at a limit: 8 engine starts in 2 minutes. A PipeWire
restart counts as up to two of those, so more than about 4 PipeWire restarts
in 2 minutes also reach it. Routing then shows `failed`, and audio stays
muted (never unprocessed), with a notification. To recover, wait until
PipeWire is stable, then press **Retry** in the GUI or run
`tools/ciayn-routing retry`. Alternatively, run `tools/ciayn-routing disable`
for normal audio. `ciayn-routing status` or `ciayn-doctor` shows the
state. See
[system-routing.md](docs/architecture/system-routing.md#crash-loop-limit-and-recovery).

## Manual live tests

Since M19 the live routing tests run on a **private** PipeWire + WirePlumber
(`ciayn-test-*` user units, private HOME/XDG). The real session, the real
`~/.config/wireplumber` and the default output are never used:

```bash
cd tests/live
python3 guard_safety.py                                    # the gate guard (G0-G14)
python3 gate_topology.py --engine ../../build/bin/ciayn-audio --presets ../../build/bin/ciayn-presets
python3 routing_safety.py --engine ../../build/bin/ciayn-audio --presets ../../build/bin/ciayn-presets \
    --hooks-engine <build with -DCIAYN_TEST_HOOKS=ON>/bin/ciayn-audio
cd ../..
python3 tests/gui/live_gui_lifecycle.py build/bin/ciayn-audio-gui build/bin/ciayn-audio build/bin/ciayn-presets
```

The audio-measuring suites of M12–M18 run on the same kind of private
stack (`tests/live/measure_rig.py`); they need numpy (a virtual environment
is enough). Each one fails if the real session changed: the real PipeWire
and WirePlumber processes, the default output, `~/.config/wireplumber`,
`~/.config/CiAYN`, `~/.local/state/wireplumber`, `~/.config/systemd/user`
and CiAYN's files in the real `$XDG_RUNTIME_DIR`.

```bash
B=build/bin
python3 -I tests/live/validation_private.py $B/ciayn-audio $B/ciayn-presets <work>   # routing_validation A, M, B, C, D
python3 -I tests/live/run_private.py --engine $B/ciayn-audio --presets $B/ciayn-presets -- \
    tools/control_validation.py $B/ciayn-audio tools/ciayn-ctl <work>                # M15, all phases
python3 -I tests/live/run_private.py --engine $B/ciayn-audio --presets $B/ciayn-presets -- \
    tools/pipewire_validation.py $B/ciayn-audio <work>                               # M12
python3 -I tests/gui/live_gui_routing.py  $B/ciayn-audio-gui $B/ciayn-audio $B/ciayn-presets
python3 -I tests/gui/live_gui_controls.py $B/ciayn-audio-gui $B/ciayn-audio $B/ciayn-presets <work>
python3 -I tests/gui/live_gui_presets.py  $B/ciayn-audio $B/ciayn-presets <work>
python3 -I tests/gui/live_gui_transfer.py $B/ciayn-audio-gui $B/ciayn-audio $B/ciayn-presets <work>
```

Where M19 changed the behaviour, the ported assertions are inverted to the
fail-closed one, never dropped: a stopped or crashed engine leaves
applications muted in the gate (M13–M18 expected them to play directly).
See [system-routing.md](docs/architecture/system-routing.md#validation).

## License

CiAYN Audio is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version (`SPDX-License-Identifier: GPL-3.0-or-later`). It is distributed in
the hope that it will be useful, but WITHOUT ANY WARRANTY; see
[LICENSE](LICENSE) for the full text.

CiAYN Audio contains no third-party source code. It links dynamically against
system libraries: Qt 6 (LGPL-3.0 / GPL), PipeWire and SPA (MIT) and the C++
standard library (GPL-3.0 with the GCC Runtime Library Exception), all
compatible with GPL-3.0-or-later.
