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

Milestone 01: Project foundation and PipeWire development probe.

## Build instructions

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
./build/bin/ciayn_pipewire_probe
