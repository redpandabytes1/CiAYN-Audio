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

**Milestone 16: GUI Live Controls v2.**

| Milestone | Result |
|---|---|
| Foundation | Project setup, PipeWire probe and native PipeWire filter prototype |
| DSP core | Independent DSP core: smoothing, gain, FIR equalizer, lookahead limiter, differential surround, algorithmic reverb, adaptive clarity enhancer, unified effect chain |
| M12 | `ciayn-audio`: the effect chain in a native PipeWire stereo filter |
| M13 | Opt-in system-wide routing as a WirePlumber smart filter, driven by `tools/ciayn-routing`. It never changes the default output. See [docs/architecture/system-routing.md](docs/architecture/system-routing.md). |
| M14 | `ciayn-audio-gui`: routing control (enable, stop, global bypass, preset) and read-only views of the five effects with their real values. See [docs/architecture/gui.md](docs/architecture/gui.md). |
| M15 | Runtime control: a local, user-only socket on the running `ciayn-audio` to query it and change DSP parameters and presets live, without restarting. It uses lock-free hand-over to the audio thread and honest `applied` / `superseded` acknowledgements. CLI: `tools/ciayn-ctl`. See [docs/architecture/runtime-control.md](docs/architecture/runtime-control.md). |
| M16 | The GUI's effect pages control the running engine live through the runtime-control API: every parameter, the EQ band editor, presets without a restart, a confirmation for changes that need a short reconfiguration, and the limiter's live gain reduction. Each change shows only what the engine reported (pending, applied, rejected, …). See [docs/architecture/gui.md](docs/architecture/gui.md#gui-v2-live-controls-milestone-16). |

## Build instructions

| Build | CMake option | Needs | Produces |
|---|---|---|---|
| DSP only | (default) | A C++20 compiler | DSP library and tests, `ciayn-preset-info` |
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
tools/ciayn-routing --binary build/bin/ciayn-audio enable --preset neutral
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
```

Changes made with `ciayn-ctl` last until the engine stops; they are not
saved. Parameters that change latency need `--allow-reconfigure`, which
gives a short silent gap.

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
