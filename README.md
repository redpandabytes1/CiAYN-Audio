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

**Milestone 18: Preset Import, Export & Backup v1.**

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

## Running

```bash
# Desktop GUI. Starts nothing by itself; closing it leaves routing as it is.
# While routing runs, its effect pages control the engine live (M16).
./build/bin/ciayn-audio-gui

# Command line
tools/ciayn-routing status
tools/ciayn-routing --binary build/bin/ciayn-audio enable   # the startup preset (default --preset startup)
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

`enable` starts a temporary routing service that lasts until `disable` or
logout. Persistent routing is a separate, explicit step:
`ciayn-routing install`, then `enable --persistent`. Neither the GUI nor a
plain `enable` does this.

## Manual live tests

These use temporary PipeWire test sinks only:

- `tools/pipewire_validation.py` (M12), `tools/routing_validation.py`
  (M13) and `tools/control_validation.py` (M15). All three need numpy.
- `tests/gui/live_gui_routing.py` (M14):

```bash
python3 -I tests/gui/live_gui_routing.py build/bin/ciayn-audio-gui build/bin/ciayn-audio
```

- `tests/gui/live_gui_controls.py` (M16, needs numpy): live changes through
  the GUI, measured in the audio:

```bash
python3 -I tests/gui/live_gui_controls.py build/bin/ciayn-audio-gui build/bin/ciayn-audio /tmp/ciayn-m16
```

- `tests/gui/live_gui_presets.py` (M17, needs numpy): startup restore, live
  and reconfiguring custom loads, save-as, a crash restart, deleting the
  active startup preset and a corrupt startup file, measured in the audio
  (a temporary preset directory; `~/.config/CiAYN` is not touched):

```bash
python3 tests/gui/live_gui_presets.py build/bin/ciayn-audio build/bin/ciayn-presets /tmp/ciayn-m17
```

- `tests/gui/live_gui_transfer.py` (M18, needs numpy): export, import,
  backup and restore through the real GUI on the real engine, a preset
  updated with the CLI and detected by the engine, and a restart with the
  startup preset, measured in the audio (a temporary preset directory;
  `~/.config/CiAYN` is not touched):

```bash
python3 -I tests/gui/live_gui_transfer.py build/bin/ciayn-audio-gui build/bin/ciayn-audio \
    build/bin/ciayn-presets /tmp/ciayn-m18
```
